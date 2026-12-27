// Licensed under GPLv3 or any later version
package org.citra.citra_emu.utils

import java.nio.file.Files
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.jsonArray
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
        fun fault(error: Int, body: String, verified: Boolean = true): CrashReport.Draft {
            val tag = archive.begin(66, "test", 99, device)
            val prefix = if (verified) "[GP-Session] $tag\n" else ""
            archive.finish(tag, error) { (prefix + header + body).byteInputStream() }
            return prepare(archive.reports().single { tag in it.readText().substringBefore("\n\n") })
        }
        val unmapped = "[   8.000123] HW.Memory <Error> core/memory.cpp:UnmappedAccess:1481: " +
            "unmapped Write32 0xDEADBEEF @ 0x00000004 at PC 0x00123456\n" +
            "[   8.000456] Core <Critical> core/arm/exception_handler.cpp:LogException:145: \n" +
            "Thread: PRIVATE (ID: 17)\nProcess: SECRET\nException Type: Unmapped Write\n" +
            "\nRegisters:\n0xFEEDFACE\nStack Dump:\n/sdcard/private\n"
        val core = fault(1102, unmapped)
        check("Write32 @ 0x00000004 PC 0x00123456" in core.json)
        for (secret in listOf("DEADBEEF", "FEEDFACE", "PRIVATE", "SECRET", "sdcard", "Thread"))
            check(secret !in core.json)
        check(!core.submission.exists())
        CrashReport.record(core, false)
        check(prepare(core.file) == core)
        core.submission.writeText("pending\n" + core.json.replace("00123456", "00123458"))
        check(CrashReport.prepare(core.file, "test", 34, 4096, "main") == null)
        val read = unmapped.replace("Write32 0xDEADBEEF", "Read8").replace("Unmapped Write","Unmapped Read")
        val bound = unmapped.replace("145: ", "145: [GP-Access] Write16 @ 0x00000008 PC 0x00000200")
        val precise = fault(1102, bound + read)
        check("Write16 @ 0x00000008 PC 0x00000200" in precise.json)
        check("0x00000004" !in precise.json && "DEADBEEF" !in precise.json)
        check("guestFault" !in fault(1102, bound.replace("Write16", "Read16")).json)
        check("guestFault" !in fault(1102, bound.replace("Write16", "Write16 PRIVATE")).json)
        check("guestFault" !in fault(1102, bound, false).json)
        check("Read8 @ 0x00000004" in fault(1102, read).json)
        check("guestFault" !in fault(1102, unmapped, false).json)
        for (bad in listOf(unmapped.replace("Unmapped Write", "Unmapped Read"),
            unmapped.replace("00000004", "0000000000000004"), unmapped.replace("core/memory", "user/memory"),
            unmapped.substringBefore("Exception Type"), "prefix $unmapped"))
            check("guestFault" !in fault(1102, bad).json)
        val gpu = "[   1.123456] Render.Vulkan <Critical> common/gpu_fault.h:Report:42: " +
            "[Compat1] fault=1003 stage=present pipeline result=-13 /sdcard/secret driver details\n"
        val fallback = "[  0.110] Render.Vulkan <Warning> " +
            "video_core/renderer_vulkan/renderer_vulkan.cpp:LoadFBToScreenInfo:841: " +
            "Display fallback screen=2 cause=stride\n"
        val displayed = fault(1003, fallback + fallback.replace("stride", "surface") + gpu)
        check("2 stride" in displayed.json && "2 surface" !in displayed.json)
        CrashReport.record(displayed, false)
        check(prepare(displayed.file) == displayed)
        displayed.submission.writeText("pending\n" + displayed.json.replace("2 stride", "1 format"))
        check(CrashReport.prepare(displayed.file, "test", 34, 4096, "main") == null)
        for (bad in listOf("private", "stride /sdcard/file", "address extra"))
            check("displayFallback" !in fault(1003, fallback.replace("stride", bad)).json)
        check("displayFallback" !in fault(1003, fallback, false).json)
        check("displayFallback" !in fault(1102, fallback).json)
        check("displayFallback" !in fault(1003, fallback.replace("screen=2", "screen=3")).json)
        val driver = fault(1003, gpu)
        check("present_pipeline vk=-13" in driver.json)
        check("secret" !in driver.json && "details" !in driver.json)
        CrashReport.record(driver, false)
        check(prepare(driver.file) == driver)
        driver.submission.writeText("pending\n" + driver.json.replace("main", "/sdcard/private"))
        check(CrashReport.prepare(driver.file, "test", 34, 4096, "main") == null)
        check("gpuFault" !in fault(1001, gpu).json && "gpuFault" !in fault(1003, gpu, false).json)
        check("gpuFault" !in fault(1003, gpu.replace("present pipeline", "private text")).json)
        check("gpuFault" !in fault(1003, gpu.replace("-13", "-99999999999999")).json)
        check("gpuFault" !in fault(1003, gpu.replace("-13", "-4")).json)
        check("guestFault" !in fault(1102, unmapped.replace("Write32 0xDEADBEEF", "Write32")).json)
        val nullHandle = gpu.substringBefore("result=") + "result=0 Driver returned a null pipeline\n"
        check("present_pipeline null_handle" in fault(1003, nullHandle).json)
        check("present_pipeline vk=-4" in fault(1001, gpu.replace("1003", "1001").replace("-13", "-4")).json)
        println("PASS default details, frozen payload, verified guest and GPU events, redaction, malformed and cross-session input")
        val guest = "[  0.21] Service.CFG <Info> core/hle/service/cfg/cfg.cpp:LogGuestConfig:123: " +
            "[GP-Guest] auto=true region=0 language=0 new3ds=true\n"
        val restore = "[  2.1] Core <Error> core/core.cpp:RunLoop:337: " +
            "[GP-Restore] phase=services cause=archive revision=different\n"
        val failed = fault(1101, guest + restore)
        check("New3DS auto JPN ja" in failed.json && "services archive different" in failed.json)
        check("restoreFault" !in fault(1102, restore).json)
        check("restoreFault" !in fault(1101, restore.replace("services", "PRIVATE")).json)
        for (phase in listOf("init", "init_memory", "init_cpu", "init_kernel", "init_audio",
                "init_gpu", "init_services", "init_finish"))
            check("$phase archive different" in fault(1101, restore.replace("services", phase)).json)
        check("guestSystem" !in fault(1101, guest.replace("region=0", "region=7")).json)
        val changed = guest.replace("true", "false").replace("region=0", "region=4")
            .replace("language=0", "language=6")
        val latest = fault(1101, guest + changed + restore)
        check("3DS manual CHN zh_CN" in latest.json && "JPN" !in latest.json)
        check("guestSystem" !in fault(1101, guest + restore, false).json)
        CrashReport.record(latest, false)
        check(prepare(latest.file) == latest)
        latest.submission.writeText("pending\n" + latest.json.replace("CHN", "USA"))
        check(CrashReport.prepare(latest.file, "test", 34, 4096, "main") == null)
        val broken = fault(1102, unmapped.replace("Unmapped Write", "Break"))
        check("lastGuestAccess" in broken.json && "guestFault" !in broken.json && "Break" in broken.json)
        check("DEADBEEF" !in broken.json)
        val zero = gpu.substringBefore("fault=") + "fault=1002 stage=stream map result=0 Oversized reservation\n"
        check("stream_map oversized" in fault(1002, zero).json)
        check("gpuFault" !in fault(1002, zero.replace("Oversized reservation", "PRIVATE")).json)
        check("gpuFault" !in fault(1002, zero.replace("stream map", "fence wait")).json)
        check("stand_in_shader vk=-13" in fault(1003, gpu.replace("present pipeline", "stand-in shader")).json)
        check("timeline_wait vk=-4" in fault(1001,
            gpu.replace("1003", "1001").replace("-13", "-4").replace("present pipeline", "timeline wait")).json)
        check("surface_format no_format" in fault(1003, gpu.substringBefore("stage=") +
            "stage=surface format result=0 No usable swapchain format\n").json)
        val host = fault(1006, gpu.replace("1003", "1006").replace("-13", "-4"))
        check("present_pipeline host" in host.json && "vk=-4" !in host.json && "secret" !in host.json)
        println("PASS restore classification, CFG, guest break, GPU zero and non-Vulkan errors")
        val start = "[  0.010000] Config <Info> common/settings.cpp:operator():83: "
        val config = start + "Renderer_AsyncShaders: true\n" + start + "Core_CPUClockPercentage: 105\n" +
            start + "Renderer_PostProcessingShader: SECRET\n" + start + "Renderer_GraphicsAPI: Vulkan\n" +
            start + "Renderer_FrameLimit: /sdcard/private\n" +
            "[  0.035000] Frontend <Info> main/jni/native.cpp:operator():723: [GP-Launch] creating renderer at 35 ms\n"
        val load = "[  1.000000] Core <Info> core/core.cpp:RunLoop:310: Begin load of slot 4\n" +
            "[  1.050000] Core <Info> core/core.cpp:serialize:1548: [SaveFix1] Restoring memory, kernel and GPU (reuse_hw=true)\n" +
            "[  1.100000] Core <Info> core/core.cpp:serialize:1615: LoadState phases (reuse_hw=true): shutdown 1 ms, init 2 ms, cores 3 ms, services 4 ms, memory 5 ms, kernel+gpu 6 ms, post 7 ms\n" +
            "[  1.125000] Core <Info> core/savestate.cpp:LoadState:335: LoadState slot 4 finished in 125 ms (header 4 ms, stream+restore 121 ms)\n" +
            "[  1.126000] Core <Info> core/core.cpp:RunLoop:313: Load completed\n"
        val perf = "[  1.150000] HW.GPU <Info> video_core/gpu.cpp:ReportDecoderWaits:1242: " +
            "Decoder thread, a vblank: 1.23 ms of work in 2.0 commands; the emulation thread waited 0.65 ms for it: SECRET\n"
        val warn = "[  1.200000] Service.FS <Warning> core/file_sys/savedata_archive.cpp:Open:229: PRIVATE\n"
        val detailed = fault(1101, config + load + perf + warn.repeat(37) +
            "[  1.201000] PRIVATE <Error> foo.cpp:Name:1: PRIVATE\n")
        for (expected in listOf("Renderer_AsyncShaders","105","Vulkan","\"renderer\":35",
            "0ms load.begin","50ms load.reuse","125ms load.ms=125","126ms load.end",
            "\"kernelGpu\":6","decoder.workMs=1.23 waitMs=0.65","200ms Service.FS.Warning.229#save x37"))
            check(expected in detailed.json) { expected }
        for (hidden in listOf("SECRET","sdcard","PRIVATE","slot 4","Renderer_FrameLimit","savedata_archive"))
            check(hidden !in detailed.json)
        val unverified = fault(1101, config + load + perf + warn, false)
        check(listOf("timeline","config","launchMs","lastLoadMs").none { it in unverified.json })
        val burst = (1..180).joinToString("") { "[  $it.100000] Common.Filesystem <Error> core/file_sys/archive_backend.h:Open:$it: /private\n" }
        val large = fault(1003, config + burst + gpu)
        check(large.json.toByteArray().size in 4097..16384)
        val timeline = Json.parseToJsonElement(large.json).jsonObject["timeline"]!!.jsonArray
        check(timeline.size == 128 && "Error.54#archive" in timeline.first().toString())
        check("gpuFault" in large.json && "private" !in large.json)
        CrashReport.record(large, false)
        check(prepare(large.file) == large)
        CrashReport.record(large, true)
        check(prepare(large.file).sent)
        large.submission.writeText("pending\n" + large.json.replace("Error.54#archive", "Error.54#private"))
        check(CrashReport.prepare(large.file, "test", 34, 4096, "main") == null)
        val basic = fault(1003, config + gpu)
        val legacyJson = JsonObject(Json.parseToJsonElement(basic.json).jsonObject.filterKeys {
            it !in setOf("config", "launchMs", "timeline", "gpuFault")
        }).toString()
        basic.submission.writeText("pending\n$legacyJson")
        check(prepare(basic.file).json == legacyJson)
        println("PASS settings, launch, restore phases, waits, ordered repeats, 128 sites, >4 KiB, frozen legacy")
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
            val longFile = recovered(stream) { it + head + config + "info\n".repeat(600000) + fatal }
            val long = prepare(longFile)
            check("Vulkan.Critical.99" in long.json && "Adreno 640" in long.json)
            check("\"seconds\":0" in long.json && "\"Renderer_UseResolutionFactor\":\"5\"" in long.json)
            check("Renderer_AsyncShaders" in long.json && "launchMs" in long.json)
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
        val nativeTag = archive.begin(66, "test", 23, device.copy(updatedInstall = true))
        val nativeData = "[GP-Session] $nativeTag\n" + head + guest + "info\n".repeat(130000) +
            unmapped.substringBefore("[   8.000456]") + fallback + gpu
        CrashArchive(dir).recover({ _, start -> CrashArchive.Exit("native crash", start, 11) }) {
            nativeData.byteInputStream()
        }
        val native = prepare(archive.reports().single { nativeTag in it.readText().substringBefore("\n\n") })
        check("2 stride" in native.json && "present_pipeline vk=-13" in native.json)
        check("secret" !in native.json && "sdcard" !in native.json)
        for (value in listOf("lastGuestAccess", "New3DS auto JPN ja", "Write32 @ 0x00000004",
                "\"nativeStatus\":11", "\"updatedInstall\":true")) check(value in native.json) { value }
        for (value in listOf("DEADBEEF", "guestFault", "guestException", nativeTag)) check(value !in native.json)
        val unknownTag = archive.begin(66, "test", 23, device)
        CrashArchive(dir).recover({ _, _ -> null }) { ("[GP-Session] $unknownTag\n" + head + gpu).byteInputStream() }
        val unknown = prepare(archive.reports().single { unknownTag in it.readText().substringBefore("\n\n") })
        check(unknown.reason == "unknown" && !unknown.prompt && "present_pipeline vk=-13" in unknown.json)
        println("PASS native context without attribution, long session, unknown exit with GPU evidence")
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
