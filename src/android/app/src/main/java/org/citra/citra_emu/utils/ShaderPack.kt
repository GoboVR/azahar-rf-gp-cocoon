// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

package org.citra.citra_emu.utils

import java.io.BufferedInputStream
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.io.IOException
import java.net.HttpURLConnection
import java.net.URL
import java.util.zip.ZipInputStream
import org.citra.citra_emu.CitraApplication

/**
 * libretro's pack of RetroArch shaders (the "slang" ones, which the Vulkan renderer runs with
 * librashader): downloaded on request into the app's own files folder, which the native side reads
 * with plain file access (the user folder is reached through the storage framework).
 */
object ShaderPack {
    const val URL = "https://buildbot.libretro.com/assets/frontend/shaders_slang.zip"

    /** Where the pack is: its folders (crt, handheld, ...) are in it */
    val folder: File
        get() {
            val context = CitraApplication.appContext
            return File(context.getExternalFilesDir(null) ?: context.filesDir, "shaders/slang")
        }

    val isDownloaded: Boolean
        get() = folder.isDirectory && !folder.list().isNullOrEmpty()

    private const val PRESET_EXTENSION = ".slangp"
    private const val INDEX = "presets.txt"

    fun available(preset: String): Boolean = preset.isNotEmpty() && available(folder, preset)

    private fun available(root: File, preset: String): Boolean {
        if (!preset.endsWith(PRESET_EXTENSION, ignoreCase = true) ||
            preset.startsWith('/') || ".." in preset.split('/')
        ) return false
        val file = File(root, preset)
        return file.isFile && file.length() > 0
    }

    // An interrupted move can leave the previous pack as the only complete copy.
    @Synchronized
    fun recover(): Boolean = recover(folder)

    private fun recover(target: File): Boolean {
        val backup = File(target.parentFile, "slang.previous")
        return target.isDirectory || (!target.exists() &&
            (!backup.exists() || (backup.isDirectory && backup.renameTo(target))))
    }

    private fun publish(staging: File, target: File) {
        val backup = File(target.parentFile, "slang.previous")
        if (!recover(target) || !backup.deleteRecursively() ||
            (target.exists() && !target.renameTo(backup))
        ) throw IOException("the previous shader pack could not be backed up")
        if (!staging.renameTo(target)) {
            if (backup.exists() && !backup.renameTo(target)) {
                throw IOException("shader pack restore pending")
            }
            throw IOException("the pack could not be put in place")
        }
        backup.deleteRecursively()
    }

    /**
     * The presets in the pack, as paths in it ("handheld/lcd-grid-v2.slangp"), sorted. From the
     * index written when the pack was unpacked; a pack without one is gone through once for it.
     */
    fun presets(): List<String> {
        val root = folder
        val index = File(root, INDEX)
        if (index.isFile) {
            try {
                val entries = index.readLines().filter { available(root, it) }
                if (entries.isNotEmpty()) return entries
            } catch (_: IOException) {
                // Rebuild a missing or unreadable index from the installed files.
            }
        }
        val found = root.walkTopDown()
            .filter { it.name.endsWith(PRESET_EXTENSION, ignoreCase = true) && it.isFile && it.length() > 0 }
            .map { it.relativeTo(root).invariantSeparatorsPath }
            .sortedBy { it.lowercase() }
            .toList()
        try {
            index.writeText(found.joinToString("\n"))
        } catch (_: IOException) {
        }
        return found
    }

    class Cancelled : IOException("cancelled")

    /**
     * Downloads the pack and puts it in place of the one there was, which stays as it was if this
     * fails or is cancelled. To be called on a background thread. [progress] gets the bytes so far
     * and the total (-1 where not known) while downloading, and (-1, -1) while unpacking.
     */
    fun download(progress: (Long, Long) -> Unit, cancelled: () -> Boolean) {
        val context = CitraApplication.appContext
        val zip = File.createTempFile("shaders_slang", ".zip", context.cacheDir)
        try {
            val connection = URL(URL).openConnection() as HttpURLConnection
            connection.connectTimeout = 15000
            connection.readTimeout = 30000
            try {
                if (connection.responseCode != HttpURLConnection.HTTP_OK) {
                    throw IOException("the server answered ${connection.responseCode}")
                }
                val total = connection.contentLengthLong
                connection.inputStream.use { input ->
                    FileOutputStream(zip).use { output ->
                        val buffer = ByteArray(64 * 1024)
                        var done = 0L
                        while (true) {
                            if (cancelled()) {
                                throw Cancelled()
                            }
                            val read = input.read(buffer)
                            if (read < 0) {
                                break
                            }
                            output.write(buffer, 0, read)
                            done += read
                            progress(done, total)
                        }
                    }
                }
            } finally {
                connection.disconnect()
            }

            // Unpacked beside the pack there is, then put in its place
            progress(-1, -1)
            install(zip, cancelled)
        } finally {
            zip.delete()
        }
    }

    @Synchronized
    internal fun install(zip: File, cancelled: () -> Boolean) {
        if (cancelled()) throw Cancelled()
        val target = folder
        val staging = File(target.parentFile, "slang.new")
        if (!staging.deleteRecursively() || !staging.mkdirs()) {
            throw IOException("cannot prepare shader pack directory")
        }
        val root = staging.canonicalFile
        val stagingPath = root.path + File.separator
        val presets = mutableListOf<String>()
        try {
            ZipInputStream(BufferedInputStream(FileInputStream(zip))).use { entries ->
                var entry = entries.nextEntry
                while (entry != null) {
                    if (cancelled()) {
                        throw Cancelled()
                    }
                    val file = File(staging, entry.name).canonicalFile
                    // (Nothing written outside the folder, whatever the names in the zip)
                    if (!file.path.startsWith(stagingPath)) {
                        throw IOException(
                            "the pack has a file outside its folder: ${entry.name}"
                        )
                    }
                    if (entry.isDirectory) {
                        file.mkdirs()
                    } else {
                        file.parentFile?.mkdirs()
                        FileOutputStream(file).use { entries.copyTo(it) }
                        if (file.length() > 0 && file.name.endsWith(PRESET_EXTENSION, ignoreCase = true)) {
                            presets += file.relativeTo(root).invariantSeparatorsPath
                        }
                    }
                    entry = entries.nextEntry
                }
            }
            if (presets.isEmpty()) throw IOException("the shader pack contains no presets")
            File(staging, INDEX).writeText(
                presets.sortedBy { it.lowercase() }.joinToString("\n")
            )
            if (cancelled()) throw Cancelled()
            publish(staging, target)
        } finally {
            staging.deleteRecursively()
        }
    }
}
