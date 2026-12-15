// Licensed under GPLv3 or any later version
package org.citra.citra_emu.utils

import java.nio.file.Files
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.jsonObject

fun main() {
    val dir = Files.createTempDirectory("gp-summary-").toFile()
    try {
        val archive = CrashArchive(dir)
        val header = "[RF-Draw] title=0000000000000042 keep_all=false\n"
        val log = header + "Info: VK_DRIVER: Adreno 777\n" +
            "[  1.2] Service.FS <Error> core/file_sys/foo.cpp:Open:21: /sdcard/private-name file@example.org\n" +
            "[  1.3] Render.Vulkan <Critical> vk.cpp:Run:42: SECRET key\n" +
            "model=forged\nVK_DEVICE=forged\nsession=forged\n"
        fun prepare(file: java.io.File) = checkNotNull(CrashReport.prepare(file, "GP-Test", 34, 4096, "main"))
        val session = archive.begin(66,"1.1.0-beta14", 101)
        archive.finish(session, 1001) { log.byteInputStream() }
        val first = prepare(archive.reports().single())
        check(first == prepare(archive.reports().single()) && first.prompt)
        check(first.json.length < 4096 && first.json.contains("Service.FS.Error.21,Render.Vulkan.Critical.42"))
        check(first.json.contains("Adreno 777") && first.reason=="vk_lost")
        for (secret in listOf("session", session,"sdcard","private-name","example.org","SECRET","forged","foo.cpp","pid"))
            check(secret !in first.json)
        check(Json.parseToJsonElement(first.json).jsonObject["ramMiB"].toString()=="4096")
        fun interrupted(type: String?): CrashReport.Draft {
            val a = CrashArchive(dir)
            val mark = a.begin(67, "1.1.0-solo", 310)
            val b = CrashArchive(dir)
            b.recover({ pid, start ->
                check(pid == 310 && start == mark.substringBefore('-').toLong())
                type?.let { CrashArchive.Exit(it, start) }
            }) { log.byteInputStream() }
            return prepare(b.reports().single { mark in it.readText() }).also {
                check("events" !in it.json && "Adreno" !in it.json && it.id != first.id)
            }
        }
        for (t in listOf("Android crash","native crash","Android ANR")) check(interrupted(t).prompt)
        for (t in listOf(null,"low memory exit","user stop")) check(!interrupted(t).prompt)
        check(runCatching { CrashReport.send("http://invalid.test/v1/report", first) }.isFailure)
        val previous = archive.begin(66, "legacy", 99)
        CrashArchive(dir).recover({ _, start -> CrashArchive.Exit("native crash", start) }) {
            log.byteInputStream()
        }
        val upgraded = prepare(archive.reports().single { previous in it.readText() })
        check("events" !in upgraded.json && "versionCode" !in upgraded.json)
        val device = CrashArchive.Device(12345, 33, 3072, "GP-33")
        val head = header + "Info: VK_DEVICE: Adreno 640\nConfig: Renderer_UseResolutionFactor: 5\n"
        for (scale in listOf("0", "1.25", "1.5", "1.75", "5", "18", "18.25", "bad")) {
            val tag = archive.begin(66, "beta15", 123, device)
            val text = "[GP-Session] $tag\n${header}Config: Renderer_UseResolutionFactor: $scale\n"
            archive.finish(tag, 1001) { text.byteInputStream() }
            val report = prepare(archive.reports().single { tag in it.readText() })
            val field = Json.parseToJsonElement(report.json).jsonObject["Renderer_UseResolutionFactor"]
            if (scale in listOf("bad", "18.25")) check(field == null)
            else check(field.toString() == "\"$scale\"")
        }
        val fatal = "[ 500.4] Render.Vulkan <Critical> gpu.cpp:Fail:99: private\n"
        val many = (1..24).joinToString("") { "[ 1.0] Service.FS <Error> fs.cpp:Open:$it: foo\n" }
        fun recovered(stream: Boolean, contents: (String) -> String): java.io.File {
            val pre = ("old log\n".repeat(80000) + head + fatal)
            val tag = archive.begin(66, "beta14", 22, device, pre.length.toLong())
            val data = pre + contents("[GP-Session] $tag\n")
            val disk = java.io.File(dir, "azahar_log.txt").apply { writeText(data) }
            CrashArchive(dir).recover({ _, start -> CrashArchive.Exit("native crash", start) }) {
                if (stream) data.byteInputStream() else disk.inputStream()
            }
            return archive.reports().single { tag in it.readText().substringBefore("\n\n") }
        }
        for (stream in listOf(false, true)) {
            val longFile = recovered(stream) { it + head + "info\n".repeat(600000) + fatal }
            val long = prepare(longFile)
            check("Vulkan.Critical.99" in long.json && "Adreno 640" in long.json)
            check("\"seconds\":0" in long.json && "\"Renderer_UseResolutionFactor\":\"5\"" in long.json)
            check("private" !in long.json && longFile.length() < 530000)
            check(long == CrashReport.prepare(longFile, "OTA", 35, 2048, "main"))
            check("\"versionCode\":12345" in long.json && "\"androidApi\":33" in long.json)
            val early = prepare(recovered(stream) { "No start token yet\n" })
            check("events" !in early.json && "VK_DEVICE" !in early.json)
            val wrong = prepare(recovered(stream) { it + head.replace("0042","0043") + fatal })
            check("events" !in wrong.json && "VK_DEVICE" !in wrong.json)
            val crowded = prepare(recovered(stream) { it + head + many + fatal + many })
            check("Vulkan.Critical.99" in crowded.json && "Error.24" in crowded.json)
            check("FS.Error.1," !in crowded.json)
        }
        val retry = prepare(recovered(false) { it + head + fatal })
        CrashReport.record(retry, false)
        check(prepare(retry.file) == retry)
        CrashReport.record(retry, true)
        check(prepare(retry.file).sent && !prepare(retry.file).prompt)
        repeat(4) {
            Thread.sleep(10)
            archive.finish(archive.begin(1,"old"),1001) { null }
        }
        check(!retry.file.exists() && !retry.submission.exists())
        val legacy = prepare(archive.reports().first())
        check("versionCode" !in legacy.json)
        CrashReport.record(legacy, false)
        check(CrashReport.prepare(legacy.file, "changed",35,1,"main") == legacy)
        legacy.submission.writeText(legacy.submission.readText().dropLast(2))
        check(CrashReport.prepare(legacy.file, "changed",35,1,"main") == null)
        check(CrashReport.classify(201, "other", legacy.id) == CrashReport.Result.FAILED)
        check(CrashReport.classify(201, legacy.id, legacy.id) == CrashReport.Result.SENT)
        check(CrashReport.classify(409, null, legacy.id) == CrashReport.Result.CONFLICT)
        check(CrashReport.classify(429, null, legacy.id) == CrashReport.Result.LIMITED)
        check(CrashReport.classify(400, null, legacy.id) == CrashReport.Result.INVALID)
        println("PASS crash1.1 long log, same title, early exit, critical priority, build, frozen retry, receipts")
        println("PASS redaction, event codes, wrong game, exit classification, stable ID, HTTPS only")
    } finally {
        dir.listFiles()?.forEach { it.delete() }
        dir.delete()
    }
}
