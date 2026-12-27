// Licensed under GPLv3 or any later version
package org.citra.citra_emu.utils

import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.buildJsonObject

/** Only fixed labels and bounded numbers leave the device. Never copy a message or source path. */
internal object CrashContext {
    // See ALL_LOG_CLASSES in common/logging/filter.cpp.
    val modules = """
        Log Common Common.Filesystem Common.Memory Core Core.ARM11 Core.Timing Core.Cheats Config Savestate
        Debug Debug.Emulated Debug.GPU Debug.Breakpoint Debug.GDBStub Kernel Kernel.SVC Applet Applet.SWKBD
        Service Service.SRV Service.FRD Service.FS Service.ERR Service.ACT Service.APT Service.BOSS Service.GSP
        Service.AC Service.AM Service.PTM Service.LDR Service.MIC Service.NDM Service.NFC Service.NIM Service.NS
        Service.NWM Service.CAM Service.CECD Service.CFG Service.CSND Service.DSP Service.DLP Service.HID
        Service.HTTP Service.SOC Service.IR Service.Y2R Service.PS Service.PLGLDR Service.NEWS
        HW HW.Memory HW.LCD HW.GPU HW.AES HW.RSA HW.ECC Frontend Render Render.Software Render.OpenGL
        Render.Vulkan Audio Audio.DSP Audio.Sink Input Network Movie Loader WebService RPC_Server
    """.trim().split(Regex("""\s+""")).toSet()

    private val toggle = Regex("true|false|0|1")
    private val options = mapOf(
        "Core_UseFastInterp" to toggle,
        "Core_UseNativeExecution" to toggle,
        "Core_CPUClockPercentage" to Regex("[1-9][0-9]{0,2}"),
        "Renderer_GraphicsAPI" to Regex("Vulkan|OpenGL|Software"),
        "Renderer_AsyncShaders" to toggle,
        "Renderer_StandInShaders" to Regex("[0-2]"),
        "Renderer_AsyncPresentation" to toggle,
        "Renderer_SpirvShaderGen" to toggle,
        "Renderer_DisableSpirvOptimizer" to toggle,
        "Renderer_UseHwShader" to toggle,
        "Renderer_ShadersAccurateMul" to toggle,
        "Renderer_BottomResolutionFactor" to Regex("""0|18|(?:[1-9]|1[0-7])(?:\.(?:25|5|75))?"""),
        "Renderer_SampleCount" to Regex("0|1|2|3|4|8|16"),
        "Renderer_FrameLimit" to Regex("""1000|[0-9]{1,3}(?:\.[0-9]{1,3})?"""),
        "Renderer_VSyncNew" to toggle,
        "Renderer_SkipDuplicateFrames" to toggle,
        "Renderer_UseLimitFramesAheadOfGPU" to toggle,
        "Renderer_ScreenUpscaling" to Regex("[0-4]"),
        "Renderer_ScreenSupersampling" to toggle,
        "Renderer_TextureSampling" to Regex("GameControlled|NearestNeighbor|Linear|Smart|SharpBilinear"),
        "Renderer_TextureFilter" to Regex("None|Anime4K|Bicubic|ScaleForce|xBRZ|MMPX"),
        "Renderer_Simulate3DSGPUTimings" to toggle,
        "Mods_ExternalMods" to toggle
    )
    private val stages = mapOf(
        "loading core" to "core", "starting CPU/cache" to "cpu", "starting services" to "services",
        "services ready" to "servicesReady", "creating renderer" to "renderer",
        "loading application" to "application", "core ready" to "ready"
    )
    private val setting = Regex("""Config <Info> common/settings\.cpp:\w+(?:\(\))?:\d+: (\w{1,48}): ([a-zA-Z0-9.]{1,24})""")
    private val launch = Regex("""Frontend <Info> (?:(?:android/app/src/)?main/jni/)?native\.cpp:\w+(?:\(\))?:\d+: \[GP-Launch] ([A-Za-z /]{1,30}) at ([0-9]{1,7}) ms""")

    private val guest = Regex(
        """Service\.CFG <Info> core/hle/service/cfg/cfg\.cpp:LogGuestConfig:\d{1,6}: """ +
            """\[GP-Guest] auto=(true|false) region=(-1|[0-6]) language=(-1|[0-9]|1[01]) new3ds=(true|false)"""
    )
    private val regions = listOf("JPN", "USA", "EUR", "AUS", "CHN", "KOR", "TWN")
    private val languages = listOf("ja", "en", "fr", "de", "it", "es", "zh_CN", "ko", "nl", "pt", "ru", "zh_TW")
    private fun guestSystem(body: String): String? {
        val (auto, region, language, new3ds) = guest.matchEntire(body)?.destructured ?: return null
        val selection = if (auto == "true") "auto" else "manual"
        val model = if (new3ds == "true") "New3DS" else "3DS"
        val area = regions.getOrNull(region.toInt()) ?: "unknown"
        val lang = languages.getOrNull(language.toInt()) ?: "unknown"
        return "$model $selection $area $lang"
    }

    // Long sessions may lose the entire launch sequence from the tail. Preserve only these
    // whitelisted values from the verified head, never a second copy of the log.
    fun startup(text: String): String {
        val values = linkedMapOf<String, String>()
        for (line in text.lineSequence()) {
            if (line.length > 300) continue
            val body = line.substringAfter("] ", "")
            if (body.startsWith("Config ")) {
                val (name, value) = setting.matchEntire(body)?.destructured ?: continue
                if (options[name]?.matches(value) == true) values.putIfAbsent(name, value)
            } else if (body.startsWith("Service.CFG ") && guest.matches(body)) {
                values["guestSystem"] = body
            } else if (body.startsWith("Frontend ")) {
                val (label, ms) = launch.matchEntire(body)?.destructured ?: continue
                values.putIfAbsent(stages[label] ?: continue, ms)
            }
        }
        return buildString {
            for ((name, value) in values) appendLine("diag.$name=$value")
        }
    }

    private val site = Regex(
        """^\[ *([0-9]{1,10})\.([0-9]{1,6})] ([A-Za-z0-9_.]{1,32}) <(Info|Warning|Error|Critical)> """ +
            """([A-Za-z0-9_./-]{1,180})\.(?:cpp|h|cc):[A-Za-z_0-9()~]+:([0-9]{1,6}): """
    )
    private val decoder = Regex(
        """^Decoder thread, a vblank: ([0-9]{1,5}\.[0-9]{2}) ms of work in [0-9.]{1,10} commands; """ +
            """the emulation thread waited ([0-9]{1,5}\.[0-9]{2}) ms for it:"""
    )
    private val load = Regex("""LoadState slot \d+ finished in (\d{1,7}) ms \(header \d+ ms, stream\+restore \d+ ms\)""")
    private val phases = Regex(
        """LoadState phases \(reuse_hw=(true|false)\): shutdown (\d{1,7}) ms, init (\d{1,7}) ms, """ +
            """cores (\d{1,7}) ms, services (\d{1,7}) ms, memory (\d{1,7}) ms, kernel\+gpu (\d{1,7}) ms, post (\d{1,7}) ms"""
    )
    private val phaseNames = listOf("shutdown", "init", "cores", "services", "memory", "kernelGpu", "post")
    private val mode = Regex("""^\[UIHD] First matching texture .{1,90} adaptive mode=([0-9])$""")
    private val sources = mapOf(
        "archive_sdmc" to "sd", "savedata_archive" to "save", "fs_user" to "fs",
        "archive_backend" to "archive", "online_service" to "online", "memory" to "memory",
        "exception_handler" to "exception", "gpu_fault" to "gpu", "vk_graphics_pipeline" to "pipeline",
        "vk_font_atlas" to "font", "renderer_vulkan" to "renderer", "savestate" to "state"
    )

    private fun milestone(file: String, msg: String): String? = when (file) {
        "core", "savestate" -> when {
            msg.startsWith("Begin load of slot ") -> "load.begin"
            msg.startsWith("[SaveFix1] Slot ") && msg.endsWith(" verified, beginning restore") -> "load.verified"
            msg.startsWith("[SaveFix1] Reinitializing guest") -> "load.init"
            msg.startsWith("[SaveFix1] Restoring memory, kernel and GPU") ->
                if ("reuse_hw=true" in msg) "load.reuse" else "load.rebuild"
            msg.startsWith("[SaveFix1] Rebinding guest services") -> "load.rebind"
            msg.startsWith("LoadState slot ") -> load.matchEntire(msg)?.let { "load.ms=" + it.groupValues[1] }
            msg == "Load completed" -> "load.end"
            msg.startsWith("Begin save to slot ") -> "save.begin"
            msg == "Save completed" -> "save.end"
            else -> null
        }
        "vk_pipeline_cache" -> when {
            msg.startsWith("No pipeline cache found") -> "cache.miss"
            msg.startsWith("Loading pipeline cache for ") -> "cache.load"
            msg.startsWith("Storing the driver's pipeline cache") -> "cache.store"
            else -> null
        }
        "vk_rasterizer" -> mode.matchEntire(msg)?.let { "hd.mode=" + it.groupValues[1] }
        "vk_font_atlas" -> if (msg.startsWith("[UIHD] Redrew ")) "hd.redraw" else null
        "gpu" -> decoder.find(msg)?.let { "decoder.workMs=" + it.groupValues[1] + " waitMs=" + it.groupValues[2] }
        else -> null
    }

    fun details(header: List<String>, tail: String): JsonObject = buildJsonObject {
        val config = linkedMapOf<String, JsonPrimitive>()
        val launchMs = linkedMapOf<String, JsonPrimitive>()
        var system: String? = null
        for (line in header) {
            if (!line.startsWith("diag.")) continue
            val name = line.substringAfter("diag.").substringBefore('=')
            val value = line.substringAfter('=')
            if (name == "guestSystem") system = guestSystem(value)
            if (options[name]?.matches(value) == true) config[name] = JsonPrimitive(value)
            if (name in stages.values && value.length <= 7 && value.all { it in '0'..'9' }) {
                value.toIntOrNull()?.let { launchMs[name] = JsonPrimitive(it) }
            }
        }
        if (config.isNotEmpty()) put("config", JsonObject(config))
        if (launchMs.isNotEmpty()) put("launchMs", JsonObject(launchMs))

        // Preserve order. Merge consecutive identical sites and count repeats, so a burst
        // of the same warning cannot push the entire lead-up out of the report.
        data class Event(val ms: Long, val code: String, var count: Int = 1)
        val recent = ArrayDeque<Event>()
        for (line in tail.lineSequence()) {
            val match = site.find(line) ?: continue
            val (seconds, fraction, module, level, path, number) = match.destructured
            if (module !in modules) continue
            val file = path.substringAfterLast('/')
            val code = if (level == "Info") {
                val msg = line.substring(match.value.length)
                if (file == "cfg" && msg.startsWith("[GP-Guest] ")) {
                    guestSystem(line.substringAfter("] "))?.let { system = it }
                    continue
                }
                if (file == "core" && msg.startsWith("LoadState phases ")) {
                    val parts = phases.matchEntire(msg)?.groupValues ?: continue
                    put("lastLoadMs", JsonObject(phaseNames.mapIndexed { i, key ->
                        key to JsonPrimitive(parts[i + 2].toInt())
                    }.toMap()))
                    continue
                }
                milestone(file, msg) ?: continue
            } else {
                val tag = sources[file]?.let { "#$it" } ?: ""
                "$module.$level.$number$tag"
            }
            val ms = seconds.toLong() * 1000 + fraction.take(3).padEnd(3, '0').toLong()
            val last = recent.lastOrNull()
            if (last != null && last.code == code && level != "Info") {
                last.count++
            } else {
                if (recent.size == 128) recent.removeFirst()
                recent.addLast(Event(ms, code))
            }
        }
        system?.let { put("guestSystem", JsonPrimitive(it)) }
        if (recent.isNotEmpty()) {
            val origin = recent.minOf { it.ms }
            put("timeline", JsonArray(recent.map {
                val count = if (it.count == 1) "" else " x" + it.count
                JsonPrimitive((it.ms - origin).toString() + "ms " + it.code + count)
            }))
        }
    }
}
