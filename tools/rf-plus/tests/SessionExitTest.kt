// Licensed under GPLv3 or any later version
package org.citra.citra_emu.utils

import java.nio.file.Files

fun main() {
    val dir = Files.createTempDirectory("gp-stability2-").toFile()
    val archive = CrashArchive(dir)
    val saveFailure = SessionExit(1103, 16)
    check(saveFailure.saveFailed && saveFailure.diagnostic == 0 && saveFailure.activityResult == 16)
    for (code in 0..18) {
        val result = SessionExit(code, 16)
        check(result.activityResult == code && result.diagnostic == 0)
        archive.finish(archive.begin(1, "test"), result.diagnostic) { error("ordinary exit") }
        check(archive.reports().isEmpty())
    }
    for ((code, reason) in mapOf(
        1001 to "device lost", 1002 to "capacity", 1003 to "graphics driver",
        1004 to "initialization", 1005 to "host memory", 1006 to "host system",
        1007 to "runtime error", 1101 to "savestate restore", 1102 to "fatal emulation"
    )) {
        val result = SessionExit(code, 16)
        check(result.activityResult == if (code >= 1101) 16 else code)
        val marker = archive.begin(1, "test")
        archive.finish(marker, result.diagnostic) { "last event".byteInputStream() }
        check(archive.reports().size <= 3)
        val text = archive.reports().map { it.readText() }.single { marker in it }
        check(reason in text && text.endsWith("last event"))
        Thread.sleep(25)
    }
    dir.listFiles()!!.forEach { check(it.delete()) }
    check(dir.delete())
    println("Normal exits, loader errors, host and GPU faults, fatal restore and core exits OK")
}
