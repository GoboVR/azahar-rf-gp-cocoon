// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

package org.citra.citra_emu.utils

import android.net.Uri
import android.os.Build
import android.provider.DocumentsContract
import androidx.documentfile.provider.DocumentFile
import java.io.BufferedInputStream
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.nio.file.Files
import java.util.UUID
import java.util.zip.ZipEntry
import java.util.zip.ZipException
import java.util.zip.ZipInputStream
import org.citra.citra_emu.BuildConfig
import org.citra.citra_emu.CitraApplication
import org.citra.citra_emu.NativeLibrary
import org.citra.citra_emu.R
import org.citra.citra_emu.utils.FileUtil.inputStream
import org.citra.citra_emu.utils.FileUtil.outputStream

object GpuDriverHelper {
    private const val META_JSON_FILENAME = "meta.json"

    // Where a build that comes with a driver describes it; the driver itself is one of the app's
    // native libraries.
    private const val BUILT_IN_DRIVER_META_ASSET = "gpu_driver/meta.json"

    // In the driver installation directory: the system's driver was chosen. Without it, and
    // without a driver installed there, the one the app comes with is used.
    private const val SYSTEM_DRIVER_FILENAME = "use_system_driver"

    // In the app's files: how the trial of the driver the app comes with went.
    private const val BUILT_IN_DRIVER_TRIAL_FILENAME = "built_in_driver"

    // In place of a driver package's location.
    val SYSTEM_DRIVER: Uri = Uri.EMPTY
    val BUILT_IN_DRIVER: Uri = Uri.parse("driver:built-in")

    private const val CUSTOM_TRIAL = "custom_driver_trial"
    private const val CUSTOM_SOURCE = ".gp-source"

    private fun sourceId(uri: Uri): String = java.security.MessageDigest.getInstance("SHA-256")
        .digest(uri.toString().toByteArray()).joinToString("") { "%02x".format(it) }

    private fun matchesSource(source: String?, uri: Uri): Boolean {
        if (source == null || source == sourceId(uri)) return true
        if (uri.scheme != "file") return false
        // 1.1.2 recorded the same ZIP through the selected SAF tree. Only the
        // external storage provider uses volume-relative paths as document IDs.
        val tree = PermissionsHandler.citraDirectory
        if (tree.authority != "com.android.externalstorage.documents") return false
        val root = DocumentsContract.getTreeDocumentId(tree).trimEnd('/')
        val prefix = if (root.endsWith(':')) root else "$root/"
        val legacy = DocumentsContract.buildDocumentUriUsingTree(
            tree, "${prefix}gpu_drivers/${uri.lastPathSegment}"
        )
        return source == sourceId(legacy)
    }

    private data class Active(
        val requested: GpuDriverMetadata?,
        val builtIn: Boolean,
        val result: DriverTrial.Result,
        val source: String? = null
    ) {
        val actual = requested?.takeIf { result.loader == DriverTrial.REQUESTED }
            ?: GpuDriverMetadata()
    }

    @Volatile
    private var active = Active(null, false, DriverTrial.Result(DriverTrial.UNAVAILABLE))
    private var fileRedirectionPath: String? = null
    var driverInstallationPath: String? = null
    private var hookLibPath: String? = null

    val driverStoragePath: DocumentFile
        get() {
            val rawRoot = DirectoryInitialization.userRootRawDir()
            if (rawRoot != null) {
                val dir = File(rawRoot, "gpu_drivers")
                if (!dir.exists()) {
                    dir.mkdirs()
                }
                return DocumentFile.fromFile(dir)
            }
            val dirUri = CitraApplication.documentsTree.folderUriHelper(
                "/gpu_drivers",
                createIfNotExists = true
            )
            if (dirUri != null) {
                DocumentFile.fromTreeUri(CitraApplication.appContext, dirUri)?.let { return it }
            }
            // Fallback if documentsTree root isn't initialized yet
            val root = DocumentFile.fromTreeUri(
                CitraApplication.appContext,
                Uri.parse(DirectoryInitialization.userPath)
            ) ?: throw IOException("Missing driver storage")
            var driverDirectory = root.findFile("gpu_drivers")
            if (driverDirectory == null) {
                driverDirectory = FileUtil.createDir(root.uri.toString(), "gpu_drivers")
            }
            return driverDirectory ?: throw IOException("Cannot access GPU driver directory")
        }

    private fun selection() = DriverSelection(File(driverInstallationPath!!)) {
        Log.error("[GP-Driver] $it")
    }

    private var firstInitialization = true

    @Synchronized
    fun initializeDriverParameters(retry: Boolean = false) {
        val coldStart = firstInitialization
        firstInitialization = false
        try {
            // Initialize the file redirection directory.
            fileRedirectionPath =
                DirectoryInitialization.internalUserPath + "/gpu/vk_file_redirect/"

            // Initialize the driver installation directory.
            driverInstallationPath = CitraApplication.appContext
                .filesDir.canonicalPath + "/gpu_driver/"
        } catch (e: IOException) {
            throw RuntimeException(e)
        }

        // Recover a process exit between moving the old selection and committing the new one.
        if (!selection().recover()) {
            hookLibPath = CitraApplication.appContext.applicationInfo.nativeLibraryDir + "/"
            val loader = NativeLibrary.initializeGpuDriver(
                hookLibPath, driverInstallationPath, null, fileRedirectionPath, false, false
            )
            active = Active(null, false, DriverTrial.Result(loader, DriverTrial.Issue.STORAGE))
            Log.error("[GP-Driver] requested=unknown loader=$loader issue=STORAGE recovery=pending")
            return
        }
        initializeDirectories()

        // Profiling builds take a driver package left for them, so that driver builds can be
        // tried without going through the driver manager.
        if (BuildConfig.BUILD_TYPE == "profile") {
            installTestDriver()
        }

        // Initialize hook libraries directory.
        hookLibPath = CitraApplication.appContext.applicationInfo.nativeLibraryDir + "/"

        val installation = File(driverInstallationPath!!)
        val custom = File(installation, META_JSON_FILENAME).isFile
        val useSystem = File(installation, SYSTEM_DRIVER_FILENAME).exists()
        val builtIn = !useSystem && !custom
        val driver = when {
            useSystem -> null
            custom -> customDriverData
            else -> builtInDriverData
        }
        val directory = if (builtIn) hookLibPath!! else driverInstallationPath!!
        fun system() = NativeLibrary.initializeGpuDriver(
            hookLibPath, driverInstallationPath, null, fileRedirectionPath, false, false
        )
        val result = if (driver == null) {
            DriverTrial.Result(system())
        } else if (!isValidPackage(driver, File(directory))) {
            DriverTrial.Result(system(), DriverTrial.Issue.INVALID)
        } else {
            val library = File(directory, driver.libraryName!!)
            val record = File(
                CitraApplication.appContext.filesDir,
                if (builtIn) BUILT_IN_DRIVER_TRIAL_FILENAME else CUSTOM_TRIAL
            )
            val build = "${BuildConfig.VERSION_CODE} ${Build.FINGERPRINT}"
            val key = if (builtIn) build else {
                "$build ${driver.version} ${library.name} ${library.length()} ${library.lastModified()}"
            }
            DriverTrial.load(record, key, retry, ::system, coldStart) { probe ->
                Log.info("[GP-Driver] candidate probe=$probe retry=$retry cold_start=$coldStart")
                NativeLibrary.initializeGpuDriver(
                    hookLibPath, directory, driver.libraryName, fileRedirectionPath, probe,
                    builtIn || library.name.contains("freedreno", ignoreCase = true) ||
                        driver.name.orEmpty().contains("Turnip", ignoreCase = true)
                )
            }
        }
        // Older installations have no source record. Keep their metadata match
        // until the user explicitly installs a package again.
        val origin = File(installation, CUSTOM_SOURCE)
        val sourceId = if (custom && !useSystem) runCatching {
            if (origin.length() == 64L) origin.readText() else null
        }.getOrNull() else null
        active = Active(driver, builtIn && driver != null, result, sourceId)
        val source = when {
            driver == null -> "system"
            builtIn -> "built-in"
            else -> "custom"
        }
        Log.info("[GP-Driver] requested=$source loader=${result.loader} issue=${result.issue}")
    }

    private fun isValidPackage(driver: GpuDriverMetadata, directory: File? = null): Boolean {
        val name = driver.libraryName ?: return false
        if (driver.name.isNullOrBlank() || driver.version.isNullOrBlank() ||
            driver.minApi !in 1..Build.VERSION.SDK_INT || !name.endsWith(".so") ||
            name != File(name).name
        ) return false
        return directory == null || File(directory, name).let { it.isFile && it.length() > 0 }
    }

    /**
     * Installs test_driver.zip from the app's external files folder (where adb can put it:
     * /sdcard/Android/data/<package>/files) in place of the current driver, once: the file is
     * removed afterwards. An empty file of that name goes back to the system driver, one that is
     * no package to the driver the app comes with, which gets another trial.
     */
    private fun installTestDriver() {
        val zip = File(CitraApplication.appContext.getExternalFilesDir(null), "test_driver.zip")
        if (!zip.isFile) {
            return
        }
        try {
            val installed = selection().replace { staged ->
                if (zip.length() > 0) {
                    FileUtil.unzipToInternalStorage(BufferedInputStream(zip.inputStream()), staged)
                    true
                } else {
                    File(staged, SYSTEM_DRIVER_FILENAME).createNewFile()
                }
            }
            if (!installed) throw IOException("Cannot switch test driver")
            File(CitraApplication.appContext.filesDir, BUILT_IN_DRIVER_TRIAL_FILENAME).delete()
            Log.info("[GpuDriverHelper] Test driver of ${zip.length()} bytes installed")
        } catch (e: Exception) {
            Log.error("[GpuDriverHelper] Test driver ${zip.path} not installed: $e")
        }
        zip.delete()
    }

    fun getDrivers(): MutableList<Pair<Uri, GpuDriverMetadata>> {
        val driverZips = try {
            driverStoragePath.listFiles()
        } catch (_: IOException) {
            emptyArray()
        } catch (_: SecurityException) {
            emptyArray()
        }
        val drivers: MutableList<Pair<Uri, GpuDriverMetadata>> =
            driverZips
                .filter { it.isFile && !it.uri.lastPathSegment.orEmpty().startsWith(".gp-import-") }
                .mapNotNull {
                    val metadata = try {
                        getMetadataFromZip(it.inputStream())
                    } catch (_: IOException) {
                        return@mapNotNull null
                    } catch (_: SecurityException) {
                        return@mapNotNull null
                    }
                    metadata.name?.let { _ -> Pair(it.uri, metadata) }
                }
                .sortedByDescending { it: Pair<Uri, GpuDriverMetadata> -> it.second.name }
                .distinct()
                .toMutableList()

        drivers.add(0, Pair(SYSTEM_DRIVER, GpuDriverMetadata()))
        // The default comes first
        builtInDriverData?.let { drivers.add(0, Pair(BUILT_IN_DRIVER, it)) }
        return drivers
    }

    /**
     * Goes back to the default: the driver the app comes with, if it works here, or the system's.
     */
    @Synchronized
    fun installDefaultDriver(retry: Boolean = false) {
        if (!selection().replace { true }) throw IOException("Cannot select default driver")
        initializeDriverParameters(retry)
    }

    /**
     * The default, when it was asked for: a driver that did not work gets another trial.
     */
    fun installBuiltInDriver() {
        installDefaultDriver(retry = true)
    }

    @Synchronized
    fun installSystemDriver() {
        val installed = selection().replace { File(it, SYSTEM_DRIVER_FILENAME).createNewFile() }
        if (!installed) throw IOException("Cannot select system driver")
        initializeDriverParameters()
    }

    fun copyDriverToExternalStorage(driverUri: Uri, expected: GpuDriverMetadata): DocumentFile? {
        initializeDirectories()
        val dir = driverStoragePath
        // Different packages can have the same picker name, even while one awaits deletion.
        val name = "driver-${UUID.randomUUID()}.zip"
        val temp = if (dir.uri.scheme == "file") {
            File.createTempFile(".gp-import-", ".part", File(dir.uri.path ?: return null))
        } else null
        // SAF providers need not support renames. Always create a new document there.
        val file = if (temp != null) DocumentFile.fromFile(temp)
                   else dir.createFile("application/zip", name) ?: return null
        var published = false
        try {
            driverUri.inputStream().use { input ->
                file.outputStream().use { output -> input.copyTo(output) }
            }
            val copied = getMetadataFromZip(file.inputStream())
            if (copied != expected || !isValidPackage(copied)) return null
            val result = if (temp == null) file else {
                val target = File(temp.parentFile, name)
                Files.move(temp.toPath(), target.toPath())
                DocumentFile.fromFile(target)
            }
            published = true
            return result
        } finally {
            if (!published) file.delete()
        }
    }

    /** Validate the extracted files before replacing any active selection. */
    @Synchronized
    fun installCustomDriverPartial(driver: Uri): Boolean {
        try {
            val installed = selection().replace { staged ->
                FileUtil.unzipToInternalStorage(BufferedInputStream(driver.inputStream()), staged)
                val metadata = GpuDriverMetadata(File(staged, META_JSON_FILENAME))
                val origin = File(staged, CUSTOM_SOURCE)
                if (!isValidPackage(metadata, staged) || File(staged, SYSTEM_DRIVER_FILENAME).exists() ||
                    !origin.createNewFile()
                ) return@replace false
                origin.writeText(sourceId(driver))
                true
            }
            if (!installed) return false
            initializeDriverParameters(retry = true)
            return active.result.loader == DriverTrial.REQUESTED
        } catch (_: IOException) {
            return false
        } catch (_: SecurityException) {
            return false
        }
    }

    /**
     * Takes in a zip file and reads the meta.json file for presentation to the UI
     *
     * @param driver Zip containing driver and meta.json file
     * @return A non-null [GpuDriverMetadata] instance that may have null members
     */
    fun getMetadataFromZip(driver: InputStream): GpuDriverMetadata {
        try {
            ZipInputStream(driver).use { zis ->
                var entry: ZipEntry? = zis.nextEntry
                while (entry != null) {
                    if (!entry.isDirectory && entry.name == META_JSON_FILENAME) {
                        val size = if (entry.size == -1L) 0L else entry.size
                        return GpuDriverMetadata(zis, size)
                    }
                    entry = zis.nextEntry
                }
            }
        } catch (_: ZipException) {
        }
        return GpuDriverMetadata()
    }

    external fun supportsCustomDriverLoading(): Boolean

    // True when the device has Qualcomm's KGSL GPU driver.
    external fun isAdrenoGpu(): Boolean

    // Parse the custom driver metadata to retrieve the name.
    val customDriverData: GpuDriverMetadata
        get() = GpuDriverMetadata(File(driverInstallationPath + META_JSON_FILENAME))

    // The driver the app was built with, for whatever device; none if it was built without.
    val packagedDriverData: GpuDriverMetadata? by lazy {
        try {
            CitraApplication.appContext.assets.open(BUILT_IN_DRIVER_META_ASSET)
                .use { GpuDriverMetadata(it, 0) }
                .takeIf { it.name != null && it.libraryName != null }
        } catch (_: IOException) {
            null
        }
    }

    // That driver, if it is for this device.
    val builtInDriverData: GpuDriverMetadata? by lazy {
        packagedDriverData?.takeIf {
            it.minApi <= Build.VERSION.SDK_INT &&
                supportsCustomDriverLoading() &&
                isAdrenoGpu() &&
                File(
                    CitraApplication.appContext.applicationInfo.nativeLibraryDir,
                    it.libraryName!!
                ).isFile
        }
    }

    val currentDriverLabel: String
        get() {
            val state = active
            val context = CitraApplication.appContext
            return when (state.result.loader) {
                DriverTrial.REQUESTED -> state.actual.name.orEmpty()
                DriverTrial.SYSTEM -> context.getString(R.string.system_gpu_driver)
                else -> context.getString(R.string.gp_driver_unavailable)
            }
        }

    fun statusText(): String {
        val context = CitraApplication.appContext
        val state = active
        val label = when {
            state.result.loader != DriverTrial.REQUESTED -> currentDriverLabel
            state.builtIn -> context.getString(R.string.gp_driver_builtin, currentDriverLabel)
            else -> context.getString(R.string.gp_driver_custom, currentDriverLabel)
        }
        val issue = when (state.result.issue) {
            DriverTrial.Issue.INTERRUPTED -> R.string.gp_driver_interrupted
            DriverTrial.Issue.FAILED -> R.string.gp_driver_failed
            DriverTrial.Issue.INVALID -> R.string.gp_driver_invalid
            DriverTrial.Issue.STORAGE -> if (state.requested == null) {
                R.string.gp_driver_recovery
            } else {
                R.string.gp_driver_storage
            }
            DriverTrial.Issue.NONE -> null
        }
        val device = NativeLibrary.lastVulkanDevice()
        return listOfNotNull(
            context.getString(R.string.gp_driver_active, label),
            issue?.let { context.getString(it, state.requested?.name.orEmpty()) },
            if (device.isBlank()) context.getString(R.string.gp_driver_pending)
            else context.getString(R.string.gp_driver_last, device)
        ).joinToString("\n")
    }

    // A legacy selection can match multiple rows. Reinstall on explicit
    // selection to record the actual source instead of guessing from metadata.
    fun needsSourceRecord(driver: Pair<Uri, GpuDriverMetadata>): Boolean =
        driver.first != SYSTEM_DRIVER && driver.first != BUILT_IN_DRIVER && active.source == null

    fun isCurrentDriver(driver: Pair<Uri, GpuDriverMetadata>): Boolean {
        val state = active
        return when (state.result.loader) {
            DriverTrial.SYSTEM -> driver.first == SYSTEM_DRIVER
            DriverTrial.REQUESTED -> state.builtIn == (driver.first == BUILT_IN_DRIVER) &&
                driver.second == state.actual &&
                matchesSource(state.source, driver.first)
            else -> false
        }
    }

    fun isFailedDriver(driver: Pair<Uri, GpuDriverMetadata>): Boolean {
        val state = active
        return state.requested != null && state.result.loader != DriverTrial.REQUESTED &&
            !state.builtIn && driver.second == state.requested &&
            matchesSource(state.source, driver.first)
    }

    val canRetryInstalled: Boolean
        get() = when (active.result.issue) {
            DriverTrial.Issue.INTERRUPTED, DriverTrial.Issue.FAILED -> true
            else -> false
        }

    @Synchronized
    fun retryInstalled(): Boolean {
        if (!canRetryInstalled) return false
        initializeDriverParameters(retry = true)
        return active.result.loader == DriverTrial.REQUESTED
    }

    val isFallback: Boolean
        get() = active.requested != null && active.result.loader != DriverTrial.REQUESTED

    fun startupWarning(): String? {
        val context = CitraApplication.appContext
        return when {
            isFallback -> context.getString(R.string.gp_driver_fallback, currentDriverLabel)
            active.requested == null && active.result.issue == DriverTrial.Issue.STORAGE ->
                context.getString(R.string.gp_driver_active, currentDriverLabel) + "\n" +
                    context.getString(R.string.gp_driver_recovery)
            else -> null
        }
    }

    @Synchronized
    fun initializeDirectories() {
        // Ensure the file redirection directory exists.
        val fileRedirectionDir = File(fileRedirectionPath!!)
        if (!fileRedirectionDir.exists()) {
            fileRedirectionDir.mkdirs()
        }
        // Ensure the driver installation directory exists.
        val driverInstallationDir = File(driverInstallationPath!!)
        if (!driverInstallationDir.exists()) {
            val backup = File(driverInstallationDir.parentFile, "gpu_driver_previous")
            if (backup.exists()) throw IOException("Driver recovery pending")
            driverInstallationDir.mkdirs()
        }
    }
}
