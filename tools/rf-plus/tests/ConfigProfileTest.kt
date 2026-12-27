// Licensed under GPLv3 or any later version
package org.citra.citra_emu.utils

import java.io.File
import java.nio.file.Files

fun main() {
    val root = Files.createTempDirectory("gp-settings").toFile()
    try {
        val legacy = File(root, "config")
        val games = File(legacy, "custom").apply { mkdirs() }
        val global = File(legacy, "config.ini").apply { writeText("texture_sampling=2") }
        val game = File(games, "000400000014AD00.ini").apply { writeText("mods=1") }
        File(games, "ignored.bak").writeText("backup")
        prepareConfigProfile(root, "")
        val solo = File(legacy, "solo")
        val rc = File(legacy, "rc")
        solo.writeText("occupied")
        check(runCatching { prepareConfigProfile(root, "solo") }.exceptionOrNull() is java.io.IOException)
        check(solo.readText() == "occupied" && global.readText() == "texture_sampling=2")
        check(legacy.list()!!.none { it.startsWith(".solo-") })
        check(solo.delete())
        for (profile in listOf(solo, rc)) {
            prepareConfigProfile(root, profile.name)
            check(File(profile, "config.ini").readBytes().contentEquals(global.readBytes()))
            check(File(profile, "custom").list()!!.toList() == listOf(game.name))
            check(File(profile, "custom/${game.name}").readText() == "mods=1")
        }
        File(solo, "config.ini").writeText("texture_sampling=5")
        check(File(solo, "custom").deleteRecursively())
        prepareConfigProfile(root, "solo")
        check(!File(solo, "custom").exists())
        check(File(solo, "config.ini").readText() == "texture_sampling=5")
        check(global.readText() == "texture_sampling=2" && game.readText() == "mods=1")
        check(!File(rc, "solo").exists())
        check(File(rc, "config.ini").readText() == global.readText())
        val fresh = File(root, "new")
        prepareConfigProfile(fresh, "rc")
        check(File(fresh, "config/rc").isDirectory)
        println("PASS initial copy, independent overrides, reset, restart and empty tree")
    } finally {
        root.deleteRecursively()
    }
}
