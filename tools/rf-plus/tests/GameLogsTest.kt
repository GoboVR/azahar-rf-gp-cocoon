// Licensed under GPLv3 or any later version
package org.citra.citra_emu.utils

import java.io.File
import java.io.IOException
import java.io.InputStream
import java.nio.file.Files

fun main() {
    val root = Files.createTempDirectory("gp-game-logs").toFile()
    try {
        val packages = listOf("io.github.rfandango.azahar", "io.github.baruabee.azahar.gp")
            .flatMap { listOf(it, "$it.rc") }
        val legacy = File(root, "azahar_log.txt").apply { writeText("legacy") }
        val slots = mutableMapOf<String, Int>()
        fun start(pkg: String) = GameLogs(pkg, slots[pkg] ?: -1).also {
            File(root, it.current).writeText("startup")
        }
        fun share(logs: GameLogs) = createLogSnapshot(root) {
            File(root, logs.forSharing()).inputStream()
        }
        val sessions = packages.associateWith { pkg ->
            start(pkg).also {
                check(it.previous == null && share(it)?.readText() == "startup")
                check(it.begin() && !it.begin())
                slots[pkg] = it.slot
                File(root, it.current).writeText(pkg)
            }
        }
        for ((pkg, logs) in sessions) {
            val snapshot = checkNotNull(share(logs))
            repeat(3) {
                val restart = start(pkg)
                check(restart.previous == logs.current && restart.current != logs.current)
                check(File(root, restart.forSharing()).readText() == pkg)
            }
            val next = start(pkg)
            check(next.begin())
            slots[pkg] = next.slot
            File(root, next.current).writeText("")
            check(share(next) == null)
            File(root, next.current).writeText("second $pkg")
            check(share(next)?.readText() == "second $pkg")
            check(snapshot.readText() == pkg)
            check(share(start(pkg))?.readText() == "second $pkg")
        }
        check(root.listFiles()!!.count { it.extension == "txt" } == 9)
        check(legacy.readText() == "legacy")
        check(createLogSnapshot(root) { null } == null)
        val failure = runCatching {
            createLogSnapshot(root) {
                object : InputStream() {
                    override fun read(): Int = throw IOException("interrupted")
                }
            }
        }
        check(failure.exceptionOrNull() is IOException)
        check(File(root, "shared-logs").listFiles()!!.all { it.length() > 0 })
        println("PASS four packages, two slots, idle restarts, snapshots and failed reads")
    } finally {
        root.deleteRecursively()
    }
}
