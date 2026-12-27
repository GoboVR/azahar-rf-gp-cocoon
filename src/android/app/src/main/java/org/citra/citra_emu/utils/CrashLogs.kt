// Licensed under GPLv3 or any later version
package org.citra.citra_emu.utils

import android.app.ActivityManager
import android.app.ApplicationExitInfo
import android.os.Build
import java.io.File
import java.io.InputStream
import org.citra.citra_emu.BuildConfig
import org.citra.citra_emu.CitraApplication

internal object CrashLogs {
    private val context get() = CitraApplication.appContext
    private val archive by lazy { CrashArchive(File(context.noBackupFilesDir, "compat1")) }

    // Snapshot only the comparison once per process, never the package timestamps.
    private val updatedInstall by lazy {
        runCatching {
            val info = context.packageManager.getPackageInfo(context.packageName, 0)
            if (info.firstInstallTime > 0 && info.lastUpdateTime >= info.firstInstallTime)
                info.lastUpdateTime > info.firstInstallTime else null
        }.getOrNull()
    }

    private fun warn(error: Throwable) {
        android.util.Log.w("Azahar", "Compat1 log unavailable", error)
    }

    // A running marker alone also occurs on force-stop, low memory or reboot.
    private fun exitReason(pid: Int, start: Long): CrashArchive.Exit? {
        if (Build.VERSION.SDK_INT < 30) return null
        val exits = context.getSystemService(ActivityManager::class.java)
            ?.getHistoricalProcessExitReasons(context.packageName, pid, 8) ?: return null
        val exit = exits.filter {
            it.pid == pid && it.processName == android.app.Application.getProcessName() &&
                it.timestamp >= start && it.timestamp <= System.currentTimeMillis()
        }.minByOrNull { it.timestamp } ?: return null
        val reason = when (exit.reason) {
            ApplicationExitInfo.REASON_CRASH -> "Android crash"
            ApplicationExitInfo.REASON_CRASH_NATIVE -> "native crash"
            ApplicationExitInfo.REASON_ANR -> "Android ANR"
            ApplicationExitInfo.REASON_LOW_MEMORY -> "low memory exit"
            ApplicationExitInfo.REASON_USER_REQUESTED, ApplicationExitInfo.REASON_USER_STOPPED ->
                "user stop"
            else -> return null
        }
        return CrashArchive.Exit(reason, exit.timestamp,
            if (exit.reason == ApplicationExitInfo.REASON_CRASH_NATIVE) exit.status else null)
    }

    fun recover(open: () -> InputStream?) {
        runCatching { archive.recover(::exitReason, open) }.onFailure(::warn)
    }

    fun begin(title: Long): String? = runCatching {
        val memory = ActivityManager.MemoryInfo()
        runCatching { context.getSystemService(ActivityManager::class.java)?.getMemoryInfo(memory) }
        val device = CrashArchive.Device(BuildConfig.VERSION_CODE, Build.VERSION.SDK_INT,
            memory.totalMem / 1048576, Build.MODEL, updatedInstall)
        val offset = runCatching {
            Log.openCurrent()?.use { (it as? java.io.FileInputStream)?.channel?.size() }
        }.getOrNull() ?: 0L
        val id = archive.begin(title, BuildConfig.VERSION_NAME, android.os.Process.myPid(), device, offset)
        runCatching {
            Log.info("[GP-Session] $id")
            Log.info(
                "[GP-Install] app=${BuildConfig.VERSION_NAME} code=${BuildConfig.VERSION_CODE} " +
                    "updatedInstall=${updatedInstall ?: "unknown"}"
            )
        }.onFailure(::warn)
        id
    }.onFailure(::warn).getOrNull()

    fun finish(id: String?, error: Int) {
        if (id != null) runCatching { archive.finish(id, error, Log::openCurrent) }.onFailure(::warn)
    }

    fun reports(): List<File> = runCatching { archive.reports() }.getOrDefault(emptyList())
}
