// Licensed under GPLv3 or any later version
package org.citra.citra_emu.utils

import android.app.ActivityManager
import android.app.ApplicationExitInfo
import android.os.Build
import androidx.documentfile.provider.DocumentFile
import java.io.File
import java.io.InputStream
import org.citra.citra_emu.BuildConfig
import org.citra.citra_emu.CitraApplication
import org.citra.citra_emu.NativeLibrary

internal object CrashLogs {
    private val context get() = CitraApplication.appContext
    private val archive by lazy { CrashArchive(File(context.noBackupFilesDir, "compat1")) }

    private fun openLog(): InputStream? {
        if (!BuildUtil.isGooglePlayBuild) {
            val root = NativeLibrary.getUserDirectory()
            if (root.isBlank()) return null
            return File(root, "log/azahar_log.txt").inputStream()
        }
        val file = DocumentFile.fromTreeUri(context, PermissionsHandler.citraDirectory)
            ?.findFile("log")?.findFile("azahar_log.txt") ?: return null
        return context.contentResolver.openInputStream(file.uri)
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
        return CrashArchive.Exit(reason, exit.timestamp)
    }

    fun recover() {
        runCatching { archive.recover(::exitReason, ::openLog) }.onFailure(::warn)
    }

    fun begin(title: Long): String? = runCatching {
        val memory = ActivityManager.MemoryInfo()
        runCatching { context.getSystemService(ActivityManager::class.java)?.getMemoryInfo(memory) }
        val device = CrashArchive.Device(BuildConfig.VERSION_CODE, Build.VERSION.SDK_INT,
            memory.totalMem / 1048576, Build.MODEL)
        val offset = runCatching {
            openLog()?.use { (it as? java.io.FileInputStream)?.channel?.size() }
        }.getOrNull() ?: 0L
        val id = archive.begin(title, BuildConfig.VERSION_NAME, android.os.Process.myPid(), device, offset)
        runCatching { Log.info("[GP-Session] $id") }.onFailure(::warn)
        id
    }.onFailure(::warn).getOrNull()

    fun finish(id: String?, error: Int) {
        if (id != null) runCatching { archive.finish(id, error, ::openLog) }.onFailure(::warn)
    }

    fun reports(): List<File> = runCatching { archive.reports() }.getOrDefault(emptyList())
}
