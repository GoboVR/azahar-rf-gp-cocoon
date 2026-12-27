// Copyright 2023 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

package org.citra.citra_emu.utils

import android.content.Context
import androidx.documentfile.provider.DocumentFile
import java.io.File
import java.io.InputStream
import org.citra.citra_emu.CitraApplication
import org.citra.citra_emu.NativeLibrary

object Log {
    private val context get() = CitraApplication.appContext
    private val slots by lazy { context.getSharedPreferences("game-logs", Context.MODE_PRIVATE) }
    private lateinit var files: GameLogs
    private lateinit var directory: android.net.Uri
    private var nativeRoot: String? = null

    // The native logger owns one file descriptor for the lifetime of this process.
    // Pin its reader to the same tree, even if the user later changes directories.
    fun start() {
        if (::files.isInitialized) return
        directory = PermissionsHandler.citraDirectory
        if (!BuildUtil.isGooglePlayBuild) nativeRoot = NativeLibrary.getUserDirectory()
        files = GameLogs(context.packageName, slots.getInt(directory.toString(), -1))
        CrashLogs.recover { files.previous?.let(::open) }
        NativeLibrary.initUserStorage(files.current, BuildUtil.storageProfile)
    }

    fun beginGame() {
        if (files.begin()) {
            // Called on the emulation thread. Persist before native execution can crash.
            if (!slots.edit().putInt(directory.toString(), files.slot).commit()) {
                android.util.Log.w("Azahar", "Could not persist game log slot")
            }
        }
    }

    private fun open(name: String): InputStream? {
        nativeRoot?.let { root ->
            if (root.isBlank()) return null
            return File(root, "log/$name").inputStream()
        }
        val file = DocumentFile.fromTreeUri(context, directory)
            ?.findFile("log")?.findFile(name) ?: return null
        return context.contentResolver.openInputStream(file.uri)
    }

    fun openCurrent() = open(files.current)

    fun openForSharing(): InputStream? {
        flush()
        return open(files.forSharing())
    }

    external fun debug(message: String)

    external fun warning(message: String)

    external fun info(message: String)

    external fun error(message: String)

    external fun critical(message: String)

    /** Writes what the log file's buffer still holds to the file. */
    external fun flush()
}
