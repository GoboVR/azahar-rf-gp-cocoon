// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

package org.citra.citra_emu

import androidx.lifecycle.Lifecycle
import androidx.lifecycle.lifecycleScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import android.Manifest.permission
import android.app.Dialog
import android.content.Context
import android.content.DialogInterface
import android.content.SharedPreferences
import android.content.pm.PackageManager
import android.content.res.Configuration
import android.net.Uri
import android.os.Bundle
import android.os.Environment
import android.provider.OpenableColumns
import android.text.Html
import android.text.TextUtils
import android.text.method.LinkMovementMethod
import android.view.Surface
import android.view.View
import android.widget.TextView
import androidx.annotation.Keep
import androidx.annotation.StringRes
import androidx.core.content.ContextCompat
import androidx.core.net.toUri
import androidx.fragment.app.DialogFragment
import androidx.preference.PreferenceManager
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import java.lang.ref.WeakReference
import java.util.Date
import org.citra.citra_emu.activities.EmulationActivity
import org.citra.citra_emu.model.Game
import org.citra.citra_emu.utils.BuildUtil
import org.citra.citra_emu.utils.EmulationSession
import org.citra.citra_emu.utils.FileUtil
import org.citra.citra_emu.utils.GraphicsUtil
import org.citra.citra_emu.utils.Log
import org.citra.citra_emu.utils.NetPlayManager
import org.citra.citra_emu.utils.RemovableStorageHelper
import org.citra.citra_emu.viewmodel.CompressProgressDialogViewModel

/**
 * Class which contains methods that interact
 * with the native side of the Citra code.
 */
object NativeLibrary {
    @Keep
    @JvmStatic
    fun onBezelWindows(secondary: Boolean, windows: IntArray) {
        org.citra.citra_emu.overlay.ScreenBezelView.layoutChanged(secondary, windows)
    }

    external fun setBezelLayout(portrait: Boolean, coordinates: IntArray?)

    @Keep
    @JvmStatic
    fun gameFontMode(id: Long): Int = org.citra.citra_emu.utils.GameFonts.mode(id)

    @Keep
    @JvmStatic
    fun readGameFont(id: Long, region: Int): ByteArray? {
        val bytes = org.citra.citra_emu.utils.GameFonts.read(id, region)
        if (bytes == null) {
            android.os.Handler(android.os.Looper.getMainLooper()).post {
                android.widget.Toast.makeText(CitraApplication.appContext,
                    R.string.gp_font_fallback, android.widget.Toast.LENGTH_LONG).show()
            }
        }
        return bytes
    }

    @Keep
    @JvmStatic
    fun drawHdGlyphs(text: String, width: Int, height: Int, fitted: Boolean): ByteArray? =
        org.citra.citra_emu.utils.HdGlyphs.render(text, width, height, fitted)

    external fun validateSharedFont(bytes: ByteArray): Boolean

    @Keep
    @JvmStatic
    fun readSharedFont(imported: Boolean): ByteArray? =
        org.citra.citra_emu.utils.SharedFont.read(CitraApplication.appContext, imported)

    external fun recoverCia(journal: String): Boolean
    external fun inspectCia(path: String): String

    /**
     * Default touchscreen device
     */
    const val TOUCHSCREEN_DEVICE = "Touchscreen"

    @Volatile
    @JvmField
    var sEmulationActivity = WeakReference<EmulationActivity?>(null)
    private var alertResult = false
    val alertLock = Object()

    init {
        try {
            System.loadLibrary("citra-android")
        } catch (ex: UnsatisfiedLinkError) {
            Log.error("[NativeLibrary] $ex")
        }
    }

    /**
     * Handles button press events for a gamepad.
     *
     * @param device The input descriptor of the gamepad.
     * @param button Key code identifying which button was pressed.
     * @param action Mask identifying which action is happening (button pressed down, or button released).
     * @return If we handled the button press.
     */
    external fun onGamePadEvent(device: String, button: Int, action: Int): Boolean

    /**
     * Handles gamepad movement events.
     *
     * @param device The device ID of the gamepad.
     * @param axis   The axis ID
     * @param xAxis The value of the x-axis represented by the given ID.
     * @param yAxis The value of the y-axis represented by the given ID
     */
    external fun onGamePadMoveEvent(device: String, axis: Int, xAxis: Float, yAxis: Float): Boolean

    /**
     * Handles gamepad movement events.
     *
     * @param device   The device ID of the gamepad.
     * @param axisId  The axis ID
     * @param axisVal The value of the axis represented by the given ID.
     */
    external fun onGamePadAxisEvent(device: String?, axisId: Int, axisVal: Float): Boolean

    /**
     * Handles touch events.
     *
     * @param xAxis  The value of the x-axis.
     * @param yAxis  The value of the y-axis
     * @param pressed To identify if the touch held down or released.
     * @return true if the pointer is within the touchscreen
     */
    external fun onTouchEvent(xAxis: Float, yAxis: Float, pressed: Boolean): Boolean

    /**
     * Handles touch movement.
     *
     * @param xAxis The value of the instantaneous x-axis.
     * @param yAxis The value of the instantaneous y-axis.
     */
    external fun onTouchMoved(xAxis: Float, yAxis: Float)

    /**
     * Handles touch events on the secondary display.
     *
     * @param xAxis  The value of the x-axis.
     * @param yAxis  The value of the y-axis.
     * @param pressed To identify if the touch held down or released.
     * @return true if the pointer is within the touchscreen
     */
    external fun onSecondaryTouchEvent(xAxis: Float, yAxis: Float, pressed: Boolean): Boolean

    /**
     * Handles touch movement on the secondary display.
     *
     * @param xAxis The value of the instantaneous x-axis.
     * @param yAxis The value of the instantaneous y-axis.
     */
    external fun onSecondaryTouchMoved(xAxis: Float, yAxis: Float)

    external fun reloadSettings()

    external fun getTitleId(filename: String): Long

    external fun getIsSystemTitle(path: String): Boolean

    /**
     * Sets the current working user directory
     * If not set, it auto-detects a location
     */
    external fun setUserDirectory(directory: String)

    data class InstalledGame(val path: String, val mediaType: Game.MediaType)

    fun getInstalledGamePaths(): Array<InstalledGame> {
        val games = getInstalledGamePathsImpl()

        return games.mapNotNull { entry ->
            entry?.let {
                val sep = it.lastIndexOf('|')
                if (sep == -1) return@mapNotNull null

                val path = it.substring(0, sep)
                val mediaType = Game.MediaType.fromInt(it.substring(sep + 1).toInt())

                InstalledGame(path, mediaType!!)
            }
        }.toTypedArray()
    }

    private external fun getInstalledGamePathsImpl(): Array<String?>

    // Create the config.ini file.
    external fun createConfigFile()
    external fun initUserStorage(filename: String, profile: String)
    external fun logUserDirectory(directory: String)

    /**
     * Set the inserted cartridge that will appear
     * in the home menu. Empty string to clear.
     */
    external fun setInsertedCartridge(path: String)

    // Reserve on the UI thread so Stop also cancels a launch queued behind directory I/O.
    private external fun prepareLaunch(): Long

    internal fun beginSession(activity: EmulationActivity): EmulationSession {
        val owner = EmulationSession.begin(prepareLaunch())
        cancelOldDialogs()
        setEmulationActivity(activity)
        return owner
    }

    internal fun endSession(owner: EmulationSession) {
        if (owner.stop()) {
            stopEmulation(owner.id)
            cancelOldDialogs()
        }
    }

    // Called on the main thread. Keep the result for a recreated Activity when detached.
    internal fun deliverSessionEvents(owner: EmulationSession) {
        if (!owner.active) return
        val activity = sEmulationActivity.get() ?: return
        if (activity.isFinishing || activity.isDestroyed ||
            activity.emulationViewModel.session !== owner ||
            activity.supportFragmentManager.isStateSaved
        ) return
        owner.takeStateError()?.let {
            val notice = Html.fromHtml(it, Html.FROM_HTML_MODE_LEGACY).toString()
            android.widget.Toast.makeText(activity, notice, android.widget.Toast.LENGTH_LONG).show()
        }
        when (val result = owner.takeExit()) {
            0 -> if (owner.takeReady()) activity.onEmulationStarted()
            CoreError.ShutdownRequested.value -> activity.finish()
            else -> EmulationErrorDialogFragment.newInstance(result, owner.id).showNow(
                activity.supportFragmentManager, EmulationErrorDialogFragment.TAG
            )
        }
    }

    external fun run(path: String, launch: Long, startupSlot: Int, expectedState: Long,
                     externalContent: Array<String>): Int

    // Surface Handling
    external fun surfaceChanged(surf: Surface)
    external fun surfaceDestroyed()

    // Second window
    external fun secondarySurfaceChanged(secondary_surface: Surface)
    external fun secondarySurfaceDestroyed()

    /**
     * Tells the core whether the secondary surface is on a display that can be seen, as opposed
     * to the hidden display that holds it while there is no second screen. The core does not
     * render to a secondary surface that is not shown.
     */
    external fun secondaryDisplayShown(shown: Boolean)

    /**
     * Unpauses emulation from a paused state.
     */
    external fun unPauseEmulation()

    /**
     * Pauses emulation.
     */
    external fun pauseEmulation()

    /**
     * Stops emulation.
     */
    private external fun stopEmulation(launch: Long)

    /**
     * Returns true if emulation is running (or is paused).
     */
    external fun isRunning(): Boolean

    /**
     * Returns the title ID of the currently running title, or 0 on failure.
     */
    external fun getRunningTitleId(): Long

    /**
     * Returns the performance stats for the current game
     */
    external fun getPerfStats(): DoubleArray

    external fun getScreenFilterStatus(): Int

    /**
     * Turns the tracking of hitches on or off. It is only needed while their overlay is shown.
     */
    external fun setHitchOverlayEnabled(enabled: Boolean)

    /**
     * Returns the text of the hitch overlay: recent hitches, their causes, and how evenly frames
     * reach the screen. Empty while hitches are not tracked.
     */
    external fun getHitchOverlayText(): String

    /**
     * Returns the names of the post-processing shaders in the "shaders" folder of the user
     * directory: its files ending in ".glsl", without that ending.
     */
    external fun getPostProcessingShaders(): Array<String>

    /**
     * Sets the folder libretro's shader pack is in (RetroArch shader presets), a path the native
     * side can read with plain file access.
     */
    external fun setShaderPresetFolder(folder: String)

    /**
     * Returns whether the app can run RetroArch shader presets (librashader is in it).
     */
    external fun isShaderPresetSupported(): Boolean

    /**
     * Notifies the core emulation that the layout should be updated
     */
    external fun updateFramebuffer(isPortrait: Boolean)

    /**
     * Swaps the top and bottom screens.
     */
    external fun swapScreens(swapScreens: Boolean, rotation: Int)

    /**
     * Reports the primary display's active refresh rate and maximum supported refresh rate
     * (in Hz) so the Vulkan renderer can determine whether direct front-buffer scanout has a
     * wide enough blanking porch.
     */
    external fun setDisplayRefreshInfo(activeHz: Float, maxSupportedHz: Float)

    /**
     * Reports the secondary display's active refresh rate and maximum supported refresh rate
     * (in Hz), or (0, 0) when detached / on the hidden virtual display.
     */
    external fun setSecondaryDisplayRefreshInfo(activeHz: Float, maxSupportedHz: Float)

    /**
     * Sets how the screens are brought to the size they are shown in, from the next frame on.
     */
    external fun setScreenUpscaling(
        upscaling: Int,
        sharpness: Int,
        bottomScreen: Boolean,
        outputResolution: Int,
        supersampling: Boolean,
        resolutionQuarters: Int
    )

    /** The current session can still use a different mode from the saved choice. */
    external fun getActiveLatencyMode(): Int

    /** Preview pacing and run-ahead without reloading input, audio or display settings. */
    external fun setLatencySettings(latencyMode: Int, runAheadFrames: Int)

    /**
     * Opens Vulkan with the given driver in place of the system's, if there is one. With
     * [probeCustomDriver] that driver has to show that it works on this device first.
     * @return DriverTrial result for the library actually opened, including system fallback.
     */
    external fun initializeGpuDriver(
        hookLibDir: String?,
        customDriverDir: String?,
        customDriverName: String?,
        fileRedirectDir: String?,
        probeCustomDriver: Boolean,
        requireTurnip: Boolean
    ): Int

    external fun lastVulkanDevice(): String

    external fun areKeysAvailable(): Boolean

    external fun getHomeMenuPath(region: Int): String

    external fun getSystemTitleIds(systemType: Int, region: Int): LongArray

    external fun areSystemTitlesInstalled(): BooleanArray

    external fun uninstallSystemFiles(old3DS: Boolean)

    external fun isFullConsoleLinked(): Boolean

    external fun unlinkConsole()

    external fun setTemporaryFrameLimit(speed: Double)

    external fun disableTemporaryFrameLimit()

    external fun playTimeManagerInit(active: Boolean)
    external fun playTimeManagerGetPlayTime(titleId: Long): Long

    private external fun uninstallTitle(titleId: Long, mediaType: Int): Boolean
    fun uninstallTitle(titleId: Long, mediaType: Game.MediaType): Boolean =
        uninstallTitle(titleId, mediaType.value)

    external fun nativeFileExists(path: String): Boolean

    external fun deleteVulkanShaderCache(titleId: Long): Boolean

    external fun addDefaultSetting(key: String, value: String)

    /** Where the app's built-in mods are unpacked (BundledMods), for the core */
    external fun setBundledModsRoot(root: String)

    /**
     * A notice from the last boot for the user (a chosen built-in mod left out, and why), once;
     * empty if there is none
     */
    external fun takeBundledModNotice(): String

    external fun downloadTitleFromNus(title: Long): InstallStatus

    private var coreErrorAlertResult = false
    private var pendingAlertLaunch = 0L
    private val coreErrorAlertLock = Object()

    private fun finishCoreAlert(launch: Long, result: Boolean) {
        synchronized(coreErrorAlertLock) {
            if (launch == 0L || pendingAlertLaunch != launch) return
            coreErrorAlertResult = result
            pendingAlertLaunch = 0L
            coreErrorAlertLock.notifyAll()
        }
    }

    private fun cancelOldDialogs() {
        synchronized(coreErrorAlertLock) {
            if (pendingAlertLaunch != 0L && !EmulationSession.accepts(pendingAlertLaunch)) {
                finishCoreAlert(pendingAlertLaunch, false)
            }
        }
        val activity = sEmulationActivity.get() ?: return
        if (activity.isDestroyed) return
        val manager = activity.supportFragmentManager
        for (tag in listOf(CoreErrorDialogFragment.TAG, EmulationErrorDialogFragment.TAG)) {
            (manager.findFragmentByTag(tag) as? DialogFragment)?.dismissAllowingStateLoss()
        }
    }

    private fun onCoreErrorImpl(
        launch: Long, title: String, message: String, canContinue: Boolean, stateError: Boolean
    ) {
        val activity = sEmulationActivity.get()?.takeIf {
            EmulationSession.accepts(launch) && !it.isFinishing && !it.isDestroyed
        }
        if (activity == null || activity.emulationViewModel.session?.id != launch ||
            activity.supportFragmentManager.isStateSaved
        ) {
            val deferred = stateError && EmulationSession.deferStateError(launch, "$title<br/>$message")
            finishCoreAlert(launch, deferred || (canContinue && activity != null))
            return
        }
        val fragment = CoreErrorDialogFragment.newInstance(launch, title, message, canContinue)
        fragment.showNow(activity.supportFragmentManager, CoreErrorDialogFragment.TAG)
    }

    /**
     * Handles a core error.
     * @return true: continue; false: abort
     */
    @Keep
    @JvmStatic
    fun onCoreError(launch: Long, error: CoreError?, details: String): Boolean {
        if (!EmulationSession.accepts(launch)) return false
        val emulationActivity = sEmulationActivity.get() ?: if (error == CoreError.ErrorSavestate) {
            CitraApplication.appContext
        } else {
            return false
        }
        val title: String
        val message: String
        val canContinue: Boolean
        when (error) {
            CoreError.ErrorSystemFiles -> {
                title = emulationActivity.getString(R.string.system_archive_not_found)
                message = emulationActivity.getString(
                    R.string.system_archive_not_found_message,
                    details.ifEmpty { emulationActivity.getString(R.string.system_archive_general) }
                )
                canContinue = true
            }

            CoreError.ErrorSavestate -> {
                title = emulationActivity.getString(R.string.save_load_error)
                message = when (details) {
                    "SaveFix1:slot_changed" -> emulationActivity.getString(R.string.state_slot_changed)
                    "SaveFix4:paused_busy" -> emulationActivity.getString(R.string.state_paused_busy)
                    "SaveFix1:model_mismatch" -> emulationActivity.getString(R.string.state_model_mismatch)
                    else -> emulationActivity.getString(
                        R.string.savestate_error_message,
                        TextUtils.htmlEncode(details)
                    )
                }
                canContinue = true
            }

            CoreError.ErrorSavestateUnrecoverable -> {
                title = emulationActivity.getString(R.string.save_load_error)
                message = emulationActivity.getString(
                    R.string.savestate_unrecoverable_message,
                    TextUtils.htmlEncode(details)
                )
                canContinue = false
            }

            CoreError.ErrorArticDisconnected -> {
                title = emulationActivity.getString(R.string.artic_base)
                message = emulationActivity.getString(R.string.artic_server_comm_error)
                canContinue = false
            }

            CoreError.ErrorN3DSApplication -> {
                title = emulationActivity.getString(R.string.invalid_system_mode)
                message = emulationActivity.getString(R.string.invalid_system_mode_message)
                canContinue = false
            }

            CoreError.ErrorCoreExceptionRaised -> {
                if (details == "SaveFix1:restore_failed") {
                    title = emulationActivity.getString(R.string.save_load_error)
                    message = emulationActivity.getString(R.string.state_restore_failed)
                } else {
                    title = emulationActivity.getString(R.string.fatal_error)
                    message = emulationActivity.getString(R.string.fatal_error_message)
                }
                canContinue = false
            }

            CoreError.ErrorSavestateBuildMismatch -> {
                title = emulationActivity.getString(R.string.core_error_savestate_build_mismatch)
                message =
                    emulationActivity.getString(R.string.savestate_build_mismatch_message, details)
                canContinue = true
            }

            CoreError.ErrorShaderCacheCrash -> {
                title = emulationActivity.getString(R.string.shader_cache_crash)
                message = emulationActivity.getString(R.string.shader_cache_crash_message)
                canContinue = true
            }

            CoreError.ErrorUnknown -> {
                title = emulationActivity.getString(R.string.fatal_error)
                val baseMessage = emulationActivity.getString(R.string.fatal_error_message)
                message = if (details.isNotEmpty()) {
                    "$baseMessage<br/><br/>${TextUtils.htmlEncode(details)}"
                } else {
                    baseMessage
                }
                canContinue = true
            }

            else -> {
                return true
            }
        }

        // A fast dismissal (or a backgrounded activity) may complete before wait().
        synchronized(coreErrorAlertLock) {
            if (!EmulationSession.accepts(launch)) return false
            pendingAlertLaunch = launch
            coreErrorAlertResult = false
            android.os.Handler(android.os.Looper.getMainLooper()).post {
                onCoreErrorImpl(launch, title, message, canContinue, error == CoreError.ErrorSavestate)
            }
            try {
                while (pendingAlertLaunch == launch) coreErrorAlertLock.wait()
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
                finishCoreAlert(launch, false)
                return false
            }
            return canContinue && coreErrorAlertResult && EmulationSession.accepts(launch)
        }
    }

    @Keep
    @JvmStatic
    fun isPortraitMode(): Boolean = (
        CitraApplication.appContext.resources.configuration.orientation ==
            Configuration.ORIENTATION_PORTRAIT
        )

    @Keep
    @JvmStatic
    fun displayAlertMsg(title: String, message: String, yesNo: Boolean): Boolean {
        Log.error("[NativeLibrary] Alert: $message")
        val emulationActivity = sEmulationActivity.get()
        var result = false
        if (emulationActivity == null) {
            Log.warning("[NativeLibrary] EmulationActivity is null, can't do panic alert.")
        } else {
            // Show the AlertDialog on the main thread.
            emulationActivity.runOnUiThread {
                AlertMessageDialogFragment.newInstance(title, message, yesNo).showNow(
                    emulationActivity.supportFragmentManager,
                    AlertMessageDialogFragment.TAG
                )
            }

            // Wait for the lock to notify that it is complete.
            synchronized(alertLock) {
                try {
                    alertLock.wait()
                } catch (_: Exception) {
                }
            }
            if (yesNo) result = alertResult
        }
        return result
    }

    class AlertMessageDialogFragment : DialogFragment() {
        override fun onCreateDialog(savedInstanceState: Bundle?): Dialog {
            // Create object used for waiting.
            val builder = MaterialAlertDialogBuilder(requireContext())
                .setTitle(requireArguments().getString(TITLE))
                .setMessage(requireArguments().getString(MESSAGE))

            // If not yes/no dialog just have one button that dismisses modal,
            // otherwise have a yes and no button that sets alertResult accordingly.
            if (!requireArguments().getBoolean(YES_NO)) {
                builder
                    .setCancelable(false)
                    .setPositiveButton(android.R.string.ok) { _: DialogInterface, _: Int ->
                        synchronized(alertLock) { alertLock.notify() }
                    }
            } else {
                alertResult = false
                builder
                    .setPositiveButton(android.R.string.ok) { _: DialogInterface, _: Int ->
                        alertResult = true
                        synchronized(alertLock) { alertLock.notify() }
                    }
                    .setNegativeButton(android.R.string.cancel) { _: DialogInterface, _: Int ->
                        alertResult = false
                        synchronized(alertLock) { alertLock.notify() }
                    }
            }

            return builder.show()
        }

        companion object {
            const val TAG = "AlertMessageDialogFragment"

            const val TITLE = "title"
            const val MESSAGE = "message"
            const val YES_NO = "yesNo"

            fun newInstance(
                title: String,
                message: String,
                yesNo: Boolean
            ): AlertMessageDialogFragment {
                val args = Bundle()
                args.putString(TITLE, title)
                args.putString(MESSAGE, message)
                args.putBoolean(YES_NO, yesNo)
                val fragment = AlertMessageDialogFragment()
                fragment.arguments = args
                return fragment
            }
        }
    }

    class EmulationErrorDialogFragment : DialogFragment() {
        private lateinit var emulationActivity: EmulationActivity

        override fun onCreateDialog(savedInstanceState: Bundle?): Dialog {
            emulationActivity = requireActivity() as EmulationActivity

            val coreError = CoreError.fromInt(requireArguments().getInt(RESULT_CODE))
            val title: String
            val message: String
            when (coreError) {
                CoreError.DeviceLost, CoreError.BufferLimit, CoreError.DriverError,
                CoreError.GraphicsInit, CoreError.HostMemory, CoreError.HostSystem,
                CoreError.RuntimeFailure -> {
                    title = getString(R.string.compat_title)
                    message = getString(coreError.stringRes)
                }
                CoreError.ErrorGetLoader,
                CoreError.ErrorLoaderErrorInvalidFormat,
                CoreError.ErrorSystemMode -> {
                    title = getString(R.string.loader_error_invalid_format)
                    message = getString(R.string.loader_error_invalid_format_description)
                }

                CoreError.ErrorLoaderErrorEncrypted -> {
                    title = getString(R.string.gp_decryption_failed)
                    message = getString(R.string.gp_decryption_help)
                }

                CoreError.ErrorArticDisconnected -> {
                    title = getString(R.string.artic_base)
                    message = getString(R.string.artic_server_comm_error)
                }

                CoreError.ErrorN3DSApplication -> {
                    title = getString(R.string.loader_error_invalid_system_mode)
                    message = getString(R.string.loader_error_invalid_system_mode_description)
                }

                CoreError.ErrorLoaderErrorPatches -> {
                    title = getString(R.string.loader_error_applying_patches)
                    message = getString(R.string.loader_error_applying_patches_description)
                }

                CoreError.ErrorLoaderErrorPatchesInvalidTitle -> {
                    title = getString(R.string.loader_error_applying_patches)
                    message = getString(R.string.loader_error_patch_wrong_application)
                }

                else -> {
                    title = getString(R.string.loader_error_generic_title)
                    message = getString(
                        R.string.loader_error_generic,
                        getString(coreError.stringRes),
                        coreError.value
                    )
                }
            }

            val alert = MaterialAlertDialogBuilder(requireContext())
                .setTitle(title)
                .setMessage(
                    Html.fromHtml(
                        message,
                        Html.FROM_HTML_MODE_LEGACY
                    )
                )
                .setPositiveButton(android.R.string.ok) { _: DialogInterface?, _: Int ->
                    if (EmulationSession.accepts(requireArguments().getLong(LAUNCH))) {
                        emulationActivity.finish()
                    }
                }
                .create()
            alert.show()

            val alertMessage = alert.findViewById<View>(android.R.id.message) as TextView
            alertMessage.movementMethod = LinkMovementMethod.getInstance()

            isCancelable = false
            return alert
        }

        companion object {
            const val TAG = "EmulationErrorDialogFragment"

            const val RESULT_CODE = "resultcode"

            const val LAUNCH = "launch"

            fun newInstance(resultCode: Int, launch: Long): EmulationErrorDialogFragment {
                val args = Bundle()
                args.putLong(LAUNCH, launch)
                args.putInt(RESULT_CODE, resultCode)
                val fragment = EmulationErrorDialogFragment()
                fragment.arguments = args
                return fragment
            }
        }
    }

    fun setEmulationActivity(emulationActivity: EmulationActivity?) {
        Log.debug("[NativeLibrary] Registering EmulationActivity.")
        sEmulationActivity = WeakReference(emulationActivity)
    }

    fun clearEmulationActivity() {
        Log.debug("[NativeLibrary] Unregistering EmulationActivity.")
        sEmulationActivity.clear()
    }

    private val cameraPermissionLock = Object()
    private var cameraPermissionGranted = false
    const val REQUEST_CODE_NATIVE_CAMERA = 800

    @Keep
    @JvmStatic
    fun requestCameraPermission(): Boolean {
        val emulationActivity = sEmulationActivity.get()
        if (emulationActivity == null) {
            Log.error("[NativeLibrary] EmulationActivity not present")
            return false
        }
        if (ContextCompat.checkSelfPermission(emulationActivity, permission.CAMERA) ==
            PackageManager.PERMISSION_GRANTED
        ) {
            // Permission already granted
            return true
        }
        emulationActivity.requestPermissions(arrayOf(permission.CAMERA), REQUEST_CODE_NATIVE_CAMERA)

        // Wait until result is returned
        synchronized(cameraPermissionLock) {
            try {
                cameraPermissionLock.wait()
            } catch (ignored: InterruptedException) {
            }
        }
        return cameraPermissionGranted
    }

    fun cameraPermissionResult(granted: Boolean) {
        cameraPermissionGranted = granted
        synchronized(cameraPermissionLock) { cameraPermissionLock.notify() }
    }

    private val micPermissionLock = Object()
    private var micPermissionGranted = false
    const val REQUEST_CODE_NATIVE_MIC = 900

    @Keep
    @JvmStatic
    fun requestMicPermission(): Boolean {
        val emulationActivity = sEmulationActivity.get()
        if (emulationActivity == null) {
            Log.error("[NativeLibrary] EmulationActivity not present")
            return false
        }
        if (ContextCompat.checkSelfPermission(emulationActivity, permission.RECORD_AUDIO) ==
            PackageManager.PERMISSION_GRANTED
        ) {
            // Permission already granted
            return true
        }
        emulationActivity.requestPermissions(
            arrayOf(permission.RECORD_AUDIO),
            REQUEST_CODE_NATIVE_MIC
        )

        // Wait until result is returned
        synchronized(micPermissionLock) {
            try {
                micPermissionLock.wait()
            } catch (ignored: InterruptedException) {
            }
        }
        return micPermissionGranted
    }

    fun micPermissionResult(granted: Boolean) {
        micPermissionGranted = granted
        synchronized(micPermissionLock) { micPermissionLock.notify() }
    }

    // Notifies that the activity is now in foreground and camera devices can now be reloaded
    external fun reloadCameraDevices()

    external fun loadAmiibo(path: String?): Boolean

    external fun removeAmiibo()

    @Keep
    @JvmStatic
    fun onStateSaved(title: Long, token: Long) {
        val activity = sEmulationActivity.get() ?: return
        val generation = getStateGeneration()
        if (generation == 0L) return
        activity.runOnUiThread {
            if (!activity.isFinishing && !activity.isDestroyed &&
                sEmulationActivity.get() === activity && generation == getStateGeneration() &&
                title == getRunningTitleId()
            ) {
                org.citra.citra_emu.utils.StatePreviews.capture(activity, title, token)
            }
        }
    }

    const val SAVESTATE_SLOT_COUNT = 11
    const val QUICKSAVE_SLOT = 0

    external fun getSavestateInfo(quickOnly: Boolean = false): Array<SaveStateInfo>?

    external fun getSavestateInfoForTitle(titleId: Long): Array<SaveStateInfo>?

    external fun deleteSaveState(
        titleId: Long, movieId: Long, request: Int, expected: Long, generation: Long
    ): Boolean

    external fun getStateGeneration(): Long

    // True means the core accepted this request. Actual I/O runs on its emulation thread.
    private external fun nativeSaveState(
        slot: Int, expected: Long, generation: Long, manualPause: Boolean
    ): Boolean
    private external fun nativeLoadState(slot: Int, expected: Long, generation: Long): Boolean

    // Menu commands and shortcut intents share the reservation made by the gamepad.
    fun saveState(slot: Int, expected: Long, generation: Long = 0L): Boolean {
        val owner = sEmulationActivity.get()?.emulationViewModel?.session ?: return false
        if (!owner.canAcceptRequests || quickLoadOwner?.active == true) return false
        return nativeSaveState(slot, expected, generation, owner.manualSaveAllowed)
    }

    fun loadState(slot: Int, generation: Long = 0L, expected: Long = 0L): Boolean =
        quickLoadOwner?.active != true && nativeLoadState(slot, expected, generation)

    // All access to this token runs on the main thread. A new session never
    // waits for an old, cancelled storage query to finish.
    private var quickLoadOwner: EmulationSession? = null

    fun requestQuickLoad() {
        val activity = sEmulationActivity.get() ?: return
        val owner = activity.emulationViewModel.session ?: return
        if (quickLoadOwner === owner || !owner.canAcceptRequests || !isRunning()) return
        val generation = getStateGeneration()
        val title = getRunningTitleId()
        if (generation == 0L || title == 0L) return
        activity.lifecycleScope.launch {
            if (quickLoadOwner === owner || !owner.canAcceptRequests) return@launch
            quickLoadOwner = owner
            try {
                val states = withContext(Dispatchers.IO) { getSavestateInfo(quickOnly = true) }
                if (!owner.canAcceptRequests || sEmulationActivity.get() !== activity ||
                    activity.emulationViewModel.session !== owner || activity.isFinishing ||
                    !activity.lifecycle.currentState.isAtLeast(Lifecycle.State.RESUMED) ||
                    !isRunning() || getRunningTitleId() != title || getStateGeneration() != generation
                ) return@launch
                android.widget.Toast.makeText(activity, quickLoadMessage(states, generation),
                    android.widget.Toast.LENGTH_SHORT).show()
            } finally {
                if (quickLoadOwner === owner) quickLoadOwner = null
            }
        }
    }

    private fun quickLoadMessage(states: Array<SaveStateInfo>?, generation: Long): Int {
        if (states == null) return R.string.state_busy
        val quick = states.firstOrNull { it.isReadable && it.slot == QUICKSAVE_SLOT }
        return when {
            quick != null ->
                if (nativeLoadState(QUICKSAVE_SLOT, quick.token, generation)) R.string.loading else R.string.state_busy
            states.any { it.isReadable && it.isRecovery && it.baseSlot == QUICKSAVE_SLOT } ->
                R.string.state_backup_available
            states.any { it.slot == QUICKSAVE_SLOT } -> R.string.state_slot_changed
            else -> R.string.quickload_not_found
        }
    }

    /**
     * Logs the Citra version, Android version and, CPU.
     */
    external fun logDeviceInfo()

    enum class CompressStatus(val value: Int) {
        SUCCESS(0),
        COMPRESS_UNSUPPORTED(1),
        COMPRESS_ALREADY_COMPRESSED(2),
        COMPRESS_FAILED(3),
        DECOMPRESS_UNSUPPORTED(4),
        DECOMPRESS_NOT_COMPRESSED(5),
        DECOMPRESS_FAILED(6),
        INSTALLED_APPLICATION(7);

        companion object {
            fun fromValue(value: Int): CompressStatus =
                CompressStatus.entries.first { it.value == value }
        }
    }

    // Compression / Decompression
    private external fun compressFileNative(inputPath: String?, outputPath: String): Int

    fun compressFile(inputPath: String?, outputPath: String): CompressStatus =
        CompressStatus.fromValue(
            compressFileNative(inputPath, outputPath)
        )

    private external fun decompressFileNative(inputPath: String?, outputPath: String): Int

    fun decompressFile(inputPath: String?, outputPath: String): CompressStatus =
        CompressStatus.fromValue(
            decompressFileNative(inputPath, outputPath)
        )

    external fun getRecommendedExtension(inputPath: String?, shouldCompress: Boolean): String

    @Keep
    @JvmStatic
    fun addNetPlayMessage(type: Int, message: String) {
        val emulationActivity = sEmulationActivity.get()
        if (emulationActivity != null) {
            emulationActivity.addNetPlayMessages(type, message)
        } else {
            NetPlayManager.addNetPlayMessage(type, message)
        }
    }

    @Keep
    @JvmStatic
    fun clearChat() {
        NetPlayManager.clearChat()
    }

    external fun initMultiplayer()

    @Keep
    @JvmStatic
    fun onCompressProgress(total: Long, current: Long) {
        CompressProgressDialogViewModel.update(total, current)
    }

    @Keep
    @JvmStatic
    fun createFile(directory: String, filename: String): Boolean =
        if (FileUtil.isNativePath(directory)) {
            CitraApplication.documentsTree.createFile(directory, filename)
        } else {
            FileUtil.createFile(directory, filename) != null
        }

    @Keep
    @JvmStatic
    fun createDir(directory: String, directoryName: String): Boolean =
        if (FileUtil.isNativePath(directory)) {
            try {
                CitraApplication.documentsTree.createDir(directory, directoryName)
            } catch (e: Exception) {
                false
            }
        } else {
            FileUtil.createDir(directory, directoryName) != null
        }

    @Keep
    @JvmStatic
    fun openContentUri(path: String, openMode: String): Int = if (FileUtil.isNativePath(path)) {
        CitraApplication.documentsTree.openContentUri(path, openMode)
    } else {
        FileUtil.openContentUri(path, openMode)
    }

    @Keep
    @JvmStatic
    fun getFilesName(path: String): Array<String?> = if (FileUtil.isNativePath(path)) {
        CitraApplication.documentsTree.getFilesName(path)
    } else {
        FileUtil.getFilesName(path)
    }

    @Keep
    @JvmStatic
    fun getNativePath(uri: Uri): String {
        BuildUtil.assertNotGooglePlay()

        val context = CitraApplication.appContext
        val dirSep = "/"

        val uriString = uri.toString()
        if (!uriString.contains(":")) { // These raw URIs happen when generating the game list. Why?
            return uriString
        }

        if (uri.scheme == "file") {
            return uri.path!!
        }

        val pathSegment = uri.lastPathSegment ?: return ""
        val virtualPath = pathSegment.substringAfter(":")

        if (pathSegment.startsWith("primary:")) { // Path is located in primary storage
            val primaryStoragePath = Environment.getExternalStorageDirectory().absolutePath
            android.util.Log.v(
                "NativeLibrary",
                "Successfully resolved URI of type PRIMARY: $uri)"
            )
            return primaryStoragePath + dirSep + virtualPath
        } else if (uriString // Path is likely located in the /Download folder
                .startsWith("content://com.android.providers.downloads.documents/document/msf")
        ) {
            var fileName: String? = null
            context.contentResolver.query(
                uri,
                arrayOf(OpenableColumns.DISPLAY_NAME),
                null,
                null,
                null
            )?.use { cursor ->
                if (cursor.moveToFirst()) {
                    fileName = cursor.getString(0)
                }
            }
            if (fileName == null) {
                android.util.Log.e(
                    "NativeLibrary",
                    "Unable to resolve URI to real file (URI: $uri)"
                )
                return ""
            }
            val downloadsPath = Environment.getExternalStoragePublicDirectory(
                Environment.DIRECTORY_DOWNLOADS
            ).absolutePath
            android.util.Log.v(
                "NativeLibrary",
                "Successfully resolved URI of type DOWNLOAD with fileName '$fileName': $uri)"
            )
            return downloadsPath + dirSep + fileName
        } else { // Path is probably located on a removable storage device
            val storageIdString = pathSegment.substringBefore(":")
            val removablePath = RemovableStorageHelper.getRemovableStoragePath(
                CitraApplication.appContext,
                storageIdString
            )

            if (removablePath == null) {
                android.util.Log.e(
                    "NativeLibrary",
                    "Unknown mount location for storage device '$storageIdString' (URI: $uri)"
                )
                return ""
            }
            android.util.Log.v(
                "NativeLibrary",
                "Successfully resolved URI of type EXTERNAL: $uri)"
            )
            return removablePath + dirSep + virtualPath
        }
    }

    @Keep
    @JvmStatic
    fun getUserDirectory(): String {
        val preferences: SharedPreferences =
            PreferenceManager.getDefaultSharedPreferences(CitraApplication.appContext)
        val userDirectoryUri = preferences.getString("CITRA_DIRECTORY", "")!!.toUri()
        return getNativePath(userDirectoryUri)
    }

    @Keep
    @JvmStatic
    fun getSize(path: String): Long = if (FileUtil.isNativePath(path)) {
        CitraApplication.documentsTree.getFileSize(path)
    } else {
        FileUtil.getFileSize(path)
    }

    @Keep
    @JvmStatic
    fun getBuildFlavor(): String = BuildConfig.FLAVOR

    @Keep
    @JvmStatic
    fun isUsingAngleForOpenGL(): Boolean = GraphicsUtil.isUsingAngleForOpenGL()

    @Keep
    @JvmStatic
    fun fileExists(path: String): Boolean = if (FileUtil.isNativePath(path)) {
        CitraApplication.documentsTree.exists(path)
    } else {
        FileUtil.exists(path)
    }

    @Keep
    @JvmStatic
    fun isDirectory(path: String): Boolean = if (FileUtil.isNativePath(path)) {
        CitraApplication.documentsTree.isDirectory(path)
    } else {
        FileUtil.isDirectory(path)
    }

    @Keep
    @JvmStatic
    fun copyFile(
        sourcePath: String,
        destinationParentPath: String,
        destinationFilename: String
    ): Boolean = if (FileUtil.isNativePath(sourcePath) &&
        FileUtil.isNativePath(destinationParentPath)
    ) {
        CitraApplication.documentsTree
            .copyFile(sourcePath, destinationParentPath, destinationFilename)
    } else {
        FileUtil.copyFile(
            Uri.parse(sourcePath),
            Uri.parse(destinationParentPath),
            destinationFilename
        )
    }

    @Keep
    @JvmStatic
    fun renameFile(path: String, destinationFilename: String): Boolean =
        if (FileUtil.isNativePath(path)) {
            try {
                CitraApplication.documentsTree.renameFile(path, destinationFilename)
            } catch (e: Exception) {
                false
            }
        } else {
            FileUtil.renameFile(path, destinationFilename)
        }

    @Keep
    @JvmStatic
    fun updateDocumentLocation(sourcePath: String, destinationPath: String): Boolean =
        CitraApplication.documentsTree.updateDocumentLocation(sourcePath, destinationPath)

    @Keep
    @JvmStatic
    fun moveFile(filename: String, sourceDirPath: String, destinationDirPath: String): Boolean =
        if (FileUtil.isNativePath(sourceDirPath)) {
            try {
                CitraApplication.documentsTree.moveFile(filename, sourceDirPath, destinationDirPath)
            } catch (e: Exception) {
                false
            }
        } else {
            FileUtil.moveFile(filename, sourceDirPath, destinationDirPath)
        }

    @Keep
    @JvmStatic
    fun deleteDocument(path: String): Boolean = if (FileUtil.isNativePath(path)) {
        CitraApplication.documentsTree.deleteDocument(path)
    } else {
        FileUtil.deleteDocument(path)
    }

    enum class CoreError(val value: Int, @StringRes val stringRes: Int) {
        Success(0, R.string.core_error_success),
        ErrorNotInitialized(1, R.string.core_error_not_initialized),
        ErrorGetLoader(2, R.string.core_error_get_loader),
        ErrorSystemMode(3, R.string.core_error_system_mode),
        ErrorLoader(4, R.string.core_error_loader),
        ErrorLoaderErrorEncrypted(5, R.string.gp_decryption_failed),
        ErrorLoaderErrorInvalidFormat(6, R.string.core_error_loader_invalid_format),
        ErrorLoaderErrorGBATitle(7, R.string.core_error_loader_gba_title),
        ErrorLoaderErrorPatches(8, R.string.core_error_loader_error_patches),
        ErrorLoaderErrorPatchesInvalidTitle(9, R.string.core_error_loader_patches_invalid_title),
        ErrorSystemFiles(10, R.string.core_error_system_files),
        ErrorSavestate(11, R.string.core_error_savestate),
        ErrorArticDisconnected(12, R.string.core_error_artic_disconnected),
        ErrorN3DSApplication(13, R.string.core_error_n3ds_application),
        ErrorCoreExceptionRaised(14, R.string.core_error_core_exception_raised),
        ErrorSavestateBuildMismatch(15, R.string.core_error_savestate_build_mismatch),
        ShutdownRequested(16, R.string.core_error_shutdown_requested),
        ErrorUnknown(17, R.string.core_error_unknown),
        ErrorShaderCacheCrash(18, R.string.core_error_shader_cache_crash),
        ErrorSavestateUnrecoverable(19, R.string.core_error_savestate),
        DeviceLost(1001, R.string.compat_device_lost),
        BufferLimit(1002, R.string.compat_buffer_limit),
        DriverError(1003, R.string.compat_driver_error),
        GraphicsInit(1004, R.string.stability_graphics_init),
        HostMemory(1005, R.string.stability_host_memory),
        HostSystem(1006, R.string.stability_host_system),
        RuntimeFailure(1007, R.string.stability_runtime);

        companion object {
            fun fromInt(value: Int): CoreError = entries.find { it.value == value } ?: ErrorUnknown
        }
    }

    enum class InstallStatus {
        Success,
        ErrorFailedToOpenFile,
        ErrorFileNotFound,
        ErrorAborted,
        ErrorInvalid,
        ErrorEncrypted,
        Cancelled
    }

    class CoreErrorDialogFragment : DialogFragment() {
        private var choice: Boolean? = null
        override fun onCreateDialog(savedInstanceState: Bundle?): Dialog {
            val title = requireArguments().getString(TITLE)
            val message = requireArguments().getString(MESSAGE)
            val canContinue = requireArguments().getBoolean(CAN_CONTINUE)
            val dialog = MaterialAlertDialogBuilder(requireContext())
                .setTitle(title)
                .setMessage(
                    Html.fromHtml(
                        message,
                        Html.FROM_HTML_MODE_LEGACY
                    )
                )
            if (canContinue) {
                dialog.setPositiveButton(R.string.continue_button) { _: DialogInterface?, _: Int ->
                    choice = true
                }
            }
            dialog.setNegativeButton(R.string.abort_button) { _: DialogInterface?, _: Int ->
                choice = false
            }
            val alert = dialog.create()
            alert.show()
            val alertMessage = alert.findViewById<View>(android.R.id.message) as TextView
            alertMessage.movementMethod = LinkMovementMethod.getInstance()
            return alert
        }

        override fun onDismiss(dialog: DialogInterface) {
            super.onDismiss(dialog)
            val canContinue = requireArguments().getBoolean(CAN_CONTINUE)
            finishCoreAlert(requireArguments().getLong(LAUNCH), choice ?: canContinue)
        }

        companion object {
            const val TAG = "CoreErrorDialogFragment"
            const val LAUNCH = "launch"
            const val TITLE = "title"
            const val MESSAGE = "message"
            const val CAN_CONTINUE = "canContinue"

            fun newInstance(
                launch: Long,
                title: String,
                message: String,
                canContinue: Boolean
            ): CoreErrorDialogFragment {
                val frag = CoreErrorDialogFragment()
                val args = Bundle()
                args.putLong(LAUNCH, launch)
                args.putString(TITLE, title)
                args.putString(MESSAGE, message)
                args.putBoolean(CAN_CONTINUE, canContinue)
                frag.arguments = args
                return frag
            }
        }
    }

    @Keep
    class SaveStateInfo {
        // slot is an opaque load request. Its upper bits distinguish recovery copies.
        var slot = 0
        var token = 0L
        var movieId = 0L
        var unavailable = false
        var buildMismatch = false
        var revisionMismatch = false
        var time: Date? = null
        val baseSlot get() = slot and 0xff
        val isRecovery get() = slot != baseSlot
        val isReadable get() = !unavailable && !buildMismatch && baseSlot <= SAVESTATE_SLOT_COUNT && (slot ushr 8) in 0..2
        var riskFlags = 0
        var warningSummary = ""
    }

    /**
     * Button type for use in onTouchEvent
     */
    object ButtonType {
        const val BUTTON_A = 700
        const val BUTTON_B = 701
        const val BUTTON_X = 702
        const val BUTTON_Y = 703
        const val BUTTON_START = 704
        const val BUTTON_SELECT = 705
        const val BUTTON_HOME = 706
        const val BUTTON_ZL = 707
        const val BUTTON_ZR = 708
        const val DPAD_UP = 709
        const val DPAD_DOWN = 710
        const val DPAD_LEFT = 711
        const val DPAD_RIGHT = 712
        const val STICK_LEFT = 713
        const val STICK_LEFT_UP = 714
        const val STICK_LEFT_DOWN = 715
        const val STICK_LEFT_LEFT = 716
        const val STICK_LEFT_RIGHT = 717
        const val STICK_C = 718
        const val STICK_C_UP = 719
        const val STICK_C_DOWN = 720
        const val STICK_C_LEFT = 771
        const val STICK_C_RIGHT = 772
        const val TRIGGER_L = 773
        const val TRIGGER_R = 774
        const val DPAD = 780
        const val BUTTON_DEBUG = 781
        const val BUTTON_GPIO14 = 782

        // TODO: replace these with Hotkey buttons - they aren't native!
        const val BUTTON_SWAP = 800
        const val BUTTON_TURBO = 801
    }

    /**
     * Button states
     */
    object ButtonState {
        const val RELEASED = 0
        const val PRESSED = 1
    }
}
