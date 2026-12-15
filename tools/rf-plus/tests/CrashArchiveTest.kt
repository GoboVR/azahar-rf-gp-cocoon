// Licensed under GPLv3 or any later version
package org.citra.citra_emu.utils

import java.io.File
import java.nio.file.Files

fun main() {
    val dir = Files.createTempDirectory("gp-test-").toFile()
    val initial = CrashArchive(dir)
    val clean = initial.begin(123, "clean")
    initial.recover { error("live game") }
    initial.finish(clean, 0) { error("clean exit") }
    check(!File(dir, "running").exists() && initial.reports().isEmpty())

    val old = initial.begin(0x42, "old")
    val newer = initial.begin(0x43, "new")
    initial.finish(old, 1001) { null }
    check(initial.reports().isEmpty())
    val log = ByteArray(1200001) { (it % 251).toByte() }
    val expected = log.copyOfRange(log.size - 512 * 1024, log.size)
    val recovered = CrashArchive(dir)
    recovered.recover { log.inputStream() }
    recovered.recover { error("duplicate") }
    val saved = recovered.reports().single().readBytes()
    check(saved.copyOfRange(saved.size - expected.size, saved.size).contentEquals(expected))
    val header = saved.copyOfRange(0, saved.size - expected.size).decodeToString()
    check("interrupted (cause unknown)" in header && newer in header)
    check("title=0000000000000043" in header && "version=new" in header)
    check("elapsedMs=" !in header)
    val lines = "[RF-Draw] title=0000000000000043 keep_all=false\n" +
        "Config: Renderer_UseResolutionFactor: 5\nInfo: VK_DRIVER: NVIDIA 596.21.0.0\n" +
        "Info: VK_DEVICE: /sdcard/hidden\n"
    recovered.finish(recovered.begin(0x43, "match"), 1003) { lines.byteInputStream() }
    val context = recovered.reports().single { "version=match" in it.readText() }.readText()
        .substringBefore("\n\n")
    check("elapsedMs=" in context && "Renderer_UseResolutionFactor=5" in context)
    check("VK_DRIVER=NVIDIA 596.21.0.0" in context && "/sdcard/" !in context)
    recovered.finish(recovered.begin(0x44, "different"), 1003) { lines.byteInputStream() }
    check(recovered.reports().none {
        "version=different" in it.readText() && "VK_DRIVER=" in it.readText()
    })
    val src = File(dir, "azahar_log.txt").apply { writeBytes(log) }
    recovered.finish(recovered.begin(1, "1"), 1001) { src.inputStream() }
    val lost = recovered.reports().single { "device lost" in it.readText().take(64) }.readBytes()
    check(lost.copyOfRange(lost.size - expected.size, lost.size).contentEquals(expected))
    recovered.finish(recovered.begin(2, "1"), 1002) { throw java.io.IOException("missing") }
    check(recovered.reports().any { "capacity" in it.readText() && "No flushed" in it.readText() })
    repeat(5) {
        Thread.sleep(20)
        recovered.finish(recovered.begin(3, "1"), 1003) { "tail-$it".byteInputStream() }
    }
    check(recovered.reports().map { it.readText().takeLast(6) } == listOf("tail-4", "tail-3", "tail-2"))
    check(dir.listFiles()!!.size == 4)
    dir.listFiles()!!.forEach { check(it.delete()) }
    check(dir.delete())
    println("Clean, stale, interrupted, deduplication, seek and stream tails, missing log and rotation OK")
}
