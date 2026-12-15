// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

package org.citra.citra_emu.features.updatechecker

import android.app.PendingIntent
import android.content.Context
import android.content.Intent
import android.content.pm.PackageInfo
import android.content.pm.PackageInstaller
import android.content.pm.PackageManager
import android.os.Build
import java.io.File
import java.io.IOException
import java.util.concurrent.atomic.AtomicBoolean
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.citra.citra_emu.BuildConfig
import org.citra.citra_emu.R
import org.citra.citra_emu.features.settings.model.CitraSettings
import org.citra.citra_emu.features.settings.model.IntSetting
import org.citra.citra_emu.utils.BuildUtil
import org.citra.citra_emu.utils.Log

/**
 * This fork's releases on GitHub: the latest one, when it is newer than this app, with its notes
 * and its APK. A check runs once as the games list opens (when the setting says so) and on demand
 * from the home list; the APK is downloaded into the cache, checked to be this app, signed as
 * this app and a later build of it, and handed to the system installer, which asks the user
 * (UpdateInstallReceiver takes its answers).
 */
object UpdateChecker {
    private const val TAG = "[UpdateChecker]"
    private val transport by lazy { GpTransport(installedVersion) }

    /** Where the download of a release's APK is. */
    sealed interface Download {
        data object Idle : Download

        /** Bytes so far and in all (0: not known). */
        class Running(val done: Long, val total: Long) : Download

        /** The installer now owns cancellation. */
        data object Committing : Download

        class Failed(val reason: String) : Download

        /** The APK is with the system installer, which asks the user now. */
        data object HandedOver : Download
    }

    private val _available = MutableStateFlow<GpRelease?>(null)

    /** The newer release the last check found, or null. */
    val available: StateFlow<GpRelease?> = _available

    private val _checking = MutableStateFlow(false)

    /** A check is under way. */
    val checking: StateFlow<Boolean> = _checking

    private val _download = MutableStateFlow<Download>(Download.Idle)
    val download: StateFlow<Download> = _download

    private val startChecked = AtomicBoolean(false)

    // A download outlives the dialog that started it (a turn of the screen makes a new one)
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)
    private var downloadJob: Job? = null

    val installedVersion: String get() = BuildConfig.VERSION_NAME.substringBefore("-gp-")

    /** Release candidates are looked for too: the update channel says Prerelease. */
    val candidatesWanted: Boolean
        get() = CitraSettings.activeSettings.get(IntSetting.UPDATE_CHECK_CHANNEL) == 1

    /** Only an explicit channel choice opts into prereleases. Network and JSON errors propagate. */
    suspend fun check(): GpRelease? {
        if (!BuildUtil.supportsGpUpdates || !_checking.compareAndSet(false, true)) return null
        try {
            val includeCandidates = candidatesWanted
            val result = withContext(Dispatchers.IO) {
                transport.check(BuildUtil.isGpStandalone, includeCandidates)
            }
            if (includeCandidates != candidatesWanted) throw ChannelChanged()
            _available.value = result
            return result
        } catch (e: Exception) {
            _available.value = null
            throw e
        } finally {
            _checking.value = false
        }
    }

    /**
     * The check as the games list opens: once a process, quietly (a failure is only logged).
     * Keep recent partial downloads for the next user-initiated attempt.
     */
    suspend fun checkAtStart(context: Context): GpRelease? {
        if (!startChecked.compareAndSet(false, true)) {
            return null
        }
        return try {
            if (downloadJob?.isActive != true) {
                withContext(Dispatchers.IO) {
                    val expiry = System.currentTimeMillis() - 7L * 24 * 60 * 60 * 1000
                    File(context.cacheDir, "updates").listFiles()?.forEach {
                        if (it.isFile && it.lastModified() < expiry) it.delete()
                    }
                }
            }
            check()
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            Log.warning("$TAG The check at start failed: $e")
            null
        }
    }

    /**
     * Downloads [release]'s APK and hands it to the system installer; [download] tells how far
     * it is. Nothing happens while a download runs.
     */
    fun startDownload(context: Context, release: GpRelease) {
        if (downloadJob?.isActive == true) return
        if (release != available.value || (release.candidate && !candidatesWanted)) {
            _download.value = Download.Failed(context.getString(R.string.update_check_again))
            return
        }
        val appContext = context.applicationContext
        _download.value = Download.Running(0, release.apkSize)
        downloadJob = scope.launch {
            try {
                withContext(Dispatchers.IO) {
                    val apk = transport.fetch(File(appContext.cacheDir, "updates"), release) { done, total ->
                        _download.value = Download.Running(done, total)
                    }
                    try {
                        verify(appContext, apk, release.name)
                        withContext(Dispatchers.Main.immediate) {
                            if (release != available.value || (release.candidate && !candidatesWanted)) {
                                throw ChannelChanged()
                            }
                        }
                        install(appContext, apk)
                    } finally {
                        apk.delete()
                    }
                }
                _download.value = Download.HandedOver
            } catch (e: CancellationException) {
                _download.value = Download.Idle
                throw e
            } catch (e: Exception) {
                Log.warning("$TAG The update to ${release.name} failed: $e")
                _download.value = Download.Failed(errorText(appContext, e))
            }
        }
    }

    fun cancelDownload() {
        if (_download.value is Download.Running) downloadJob?.cancel()
    }

    /** A failure or a hand-over has been shown: the next download starts from nothing. */
    fun resetDownload() {
        if (_download.value !is Download.Running && _download.value != Download.Committing) {
            _download.value = Download.Idle
        }
    }

    private class ChannelChanged : IOException()

    fun errorText(context: Context, error: Exception): String = when (error) {
        is ChannelChanged -> context.getString(R.string.update_check_again)
        is GpTransport.RateLimited -> context.getString(R.string.update_rate_limited)
        is GpTransport.WrongFile -> context.getString(R.string.update_error_other_file)
        is GpReleases.InvalidRelease -> context.getString(R.string.update_invalid_metadata)
        is java.net.SocketTimeoutException, is java.net.UnknownHostException,
        is java.net.ConnectException -> context.getString(R.string.update_network_error)
        else -> error.message ?: error.javaClass.simpleName
    }

    @Suppress("DEPRECATION")
    private fun signers(info: PackageInfo): Set<String> {
        val signing = info.signingInfo
        val signatures = when {
            signing == null -> info.signatures
            signing.hasMultipleSigners() -> signing.apkContentsSigners
            else -> signing.signingCertificateHistory
        }
        return signatures.orEmpty().map { it.toCharsString() }.toSet()
    }

    /** The APK is this app, signed with this app's key, and built after this app. */
    private fun verify(context: Context, apk: File, version: String) {
        val manager = context.packageManager
        // An archive's signing certificates come back empty on some versions of Android: the
        // older way of asking is tried then
        @Suppress("DEPRECATION")
        val flags = PackageManager.GET_SIGNING_CERTIFICATES or PackageManager.GET_SIGNATURES
        val theirs = manager.getPackageArchiveInfo(apk.path, flags)
            ?: throw IOException(context.getString(R.string.update_error_not_an_app))
        val ours = manager.getPackageInfo(context.packageName, flags)
        if (theirs.packageName != context.packageName) {
            throw IOException(
                context.getString(R.string.update_error_other_app, theirs.packageName)
            )
        }
        if (theirs.versionName?.substringBefore("-gp-") != version) {
            throw IOException(context.getString(R.string.update_error_other_file))
        }
        @Suppress("DEPRECATION")
        val theirSigners = signers(theirs).ifEmpty {
            manager.getPackageArchiveInfo(apk.path, PackageManager.GET_SIGNATURES)
                ?.let { signers(it) }.orEmpty()
        }
        if (theirSigners.isEmpty() || theirSigners != signers(ours)) {
            throw IOException(context.getString(R.string.update_error_other_key))
        }
        if (theirs.longVersionCode <= ours.longVersionCode) {
            throw IOException(context.getString(R.string.update_error_not_newer))
        }
    }

    /**
     * The APK to the system installer (a PackageInstaller session): it asks the user, then
     * replaces this app (UpdateInstallReceiver takes its answers).
     */
    private suspend fun install(context: Context, apk: File) = withContext(Dispatchers.IO) {
        val installer = context.packageManager.packageInstaller
        // What an earlier try left behind, never answered, would only take up room
        installer.mySessions.filter { it.appPackageName == context.packageName }.forEach {
            try {
                installer.abandonSession(it.sessionId)
            } catch (e: Exception) {
                Log.warning("$TAG An earlier install session could not be given up: $e")
            }
        }
        val parameters =
            PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL)
        parameters.setAppPackageName(context.packageName)
        parameters.setSize(apk.length())
        val id = installer.createSession(parameters)
        var committed = false
        try {
            installer.openSession(id).use { session ->
                session.openWrite("base.apk", 0, apk.length()).use { output ->
                    apk.inputStream().use { input ->
                        val buffer = ByteArray(1 shl 16)
                        while (true) {
                            currentCoroutineContext().ensureActive()
                            val count = input.read(buffer)
                            if (count < 0) break
                            output.write(buffer, 0, count)
                        }
                    }
                    session.fsync(output)
                }
                val flags = PendingIntent.FLAG_UPDATE_CURRENT or
                    (if (Build.VERSION.SDK_INT >= 31) PendingIntent.FLAG_MUTABLE else 0)
                val answer = PendingIntent.getBroadcast(
                    context,
                    id,
                    Intent(context, UpdateInstallReceiver::class.java).setPackage(context.packageName),
                    flags
                )
                // Serialize the final cancellation decision with clicks on the dialog.
                withContext(Dispatchers.Main.immediate) {
                    currentCoroutineContext().ensureActive()
                    _download.value = Download.Committing
                }
                session.commit(answer.intentSender)
                committed = true
            }
        } finally {
            if (!committed) {
                try {
                    installer.abandonSession(id)
                } catch (e: Exception) {
                    Log.warning("$TAG Could not abandon update session $id: $e")
                }
            }
        }
        Log.info("$TAG ${apk.length()} bytes handed to the system installer, session $id")
    }
}
