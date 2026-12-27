// Licensed under GPLv3 or any later version
package org.citra.citra_emu.utils

import java.io.File
import java.io.IOException
import java.nio.file.Files

/** Publish once. The profile directory itself records that even deleted overrides stay deleted. */
internal fun prepareConfigProfile(root: File, profile: String) {
    if (profile.isEmpty()) return
    val config = File(root, "config")
    val target = File(config, profile)
    if (target.isDirectory) return
    if (!config.isDirectory && !config.mkdirs()) throw IOException("Cannot create config directory")

    // Copy just the two INI locations. The parent may contain other packages' profiles.
    val stage = Files.createTempDirectory(config.toPath(), ".$profile-").toFile()
    try {
        val global = File(config, "config.ini")
        if (global.isFile) global.copyTo(File(stage, global.name))
        val overrides = File(config, "custom")
        if (overrides.isDirectory) {
            val entries = overrides.listFiles() ?: throw IOException("Cannot list game settings")
            for (ini in entries) {
                if (ini.isFile && ini.extension.equals("ini", ignoreCase = true)) {
                    ini.copyTo(File(stage, "custom/${ini.name}"))
                }
            }
        }
        Files.move(stage.toPath(), target.toPath())
    } finally {
        if (stage.exists()) stage.deleteRecursively()
    }
}
