// Licensed under GPLv3 or any later version
package org.citra.citra_emu.utils

import java.io.File
import java.io.FileOutputStream
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.net.URL
import java.util.UUID
import javax.net.ssl.HttpsURLConnection
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put

/** Only emit a fixed schema. No free-form log messages, paths, session markers or stack dumps. */
internal object CrashReport {
    private val reasons = mapOf(
        "Vulkan device lost" to "vk_lost",
        "Vulkan capacity or allocation failure" to "vk_capacity",
        "graphics driver error" to "driver",
        "Vulkan initialization failed" to "vk_init",
        "host memory allocation failed" to "allocation",
        "host system error" to "host",
        "emulation runtime error" to "runtime",
        "savestate restore failed after teardown" to "restore",
        "fatal emulation core error" to "core",
        "Android crash" to "java",
        "native crash" to "native",
        "Android ANR" to "anr",
        "low memory exit" to "memory",
        "user stop" to "stop"
    )
    private val safe = Regex("""[A-Za-z0-9 ._()+-]{1,96}""")
    // Keep in sync with the Android quarter-step selector and the report Worker.
    private val scale = Regex("""(?:0|18|(?:[1-9]|1[0-7])(?:\.(?:25|5|75))?)""")
    private val site = Regex(
        """^\[\s*[0-9.]+\] ([A-Za-z0-9_.]{1,32}) <(Error|Critical)> [A-Za-z0-9_./-]{1,180}\.(?:cpp|h|cc):[A-Za-z_0-9()~]+:(\d{1,6}): """
    )
    enum class Result { SENT, CONFLICT, LIMITED, INVALID, FAILED }
    private const val MAX_REPORT_BYTES = 16 * 1024
    data class Draft(val id: String, val reason: String, val json: String, val file: File, val sent: Boolean) {
        val submission get() = File(file.parentFile, file.name + ".submission")
        val prompt get() = !sent && reason !in setOf("unknown", "stop", "memory")
    }

    // Read only known native sites. The optional write operand is deliberately not captured.
    private val timestamp = """\[ *[0-9]{1,10}\.[0-9]{1,6}\] """
    private val memorySite = Regex(
        timestamp + """HW\.Memory <Error> core/memory\.cpp:UnmappedAccess:\d{1,6}: unmapped (Read|Write)(8|16|32|64)""" +
            """(?: 0x[0-9A-F]{8,16})? @ (0x[0-9A-F]{8}) at PC (0x[0-9A-F]{8})"""
    )
    private val exceptionSite = Regex(
        timestamp + """Core <Critical> core/arm/exception_handler\.cpp:LogException:\d{1,6}: *""" +
            """(?:\[GP-Access] (Read|Write)(8|16|32|64) @ (0x[0-9A-F]{8}) PC (0x[0-9A-F]{8}))?"""
    )
    private val displaySite = Regex(
        timestamp + """Render\.Vulkan <Warning> video_core/renderer_vulkan/renderer_vulkan\.cpp:LoadFBToScreenInfo:\d{1,6}: """ +
            """Display fallback screen=([012]) cause=(address|format|stride|extent|surface)"""
    )
    private val restoreSite = Regex(
        timestamp + """Core <Error> core/core\.cpp:RunLoop:\d{1,6}: \[GP-Restore] """ +
            """phase=(prefix|shutdown|init|init_memory|init_kernel|init_cpu|init_audio|init_services|init_gpu|init_finish|clear|timing|cores|services|archives|dsp|memory|kernel|gpu|movie|rebind|cache|post|trailer) """ +
            """cause=(archive|stream|allocation|system|gpu|other) revision=(same|different)"""
    )
    private val gpuSite = Regex(
        timestamp + """Render\.Vulkan <Critical> common/gpu_fault\.h:Report:\d{1,6}: \[Compat1] fault=(100[1-7]) """ +
            """stage=([A-Za-z -]{1,40}) result=(-?\d{1,10}) .{0,512}"""
    )
    private val gpuStages = setOf(
        "present pipeline", "optional pipeline", "cursor pipeline", "graphics pipeline",
        "Compute pipeline", "Depth stencil blit pipeline", "Filter pipeline", "shader module", "present",
        "acquire", "direct acquire", "presentation submit", "presentation image", "presentation fence",
        "texture image", "buffer allocation", "command buffer allocation", "descriptor set allocation",
        "command worker", "game launch or execution", "timeline refresh", "timeline wait",
        "timeline submit", "fence submit", "fence wait", "memory type", "stream map", "download",
        "stream commit", "readback", "allocation", "surface format", "swapchain images", "core loop",
        "GPU decoder", "renderer drain", "renderer idle", "display texture", "screenshot staging",
        "urgent pipeline", "pipeline build", "pipeline optimizer", "pipeline cache worker",
        "pipeline cache read", "driver cache writer", "fence worker", "presentation", "window drain",
        "window idle", "Android surface recreation", "shader worker", "shader cache append",
        "stand-in shader", "stand-in cache"
    )
    private val gpuReasons = mapOf(
        "1001" to "vk_lost", "1002" to "vk_capacity", "1003" to "driver", "1004" to "vk_init",
        "1005" to "allocation", "1006" to "host", "1007" to "runtime"
    )
    private val zeroResults = mapOf(
        "1002 memory type No compatible host-visible heap" to "no_heap",
        "1002 stream map Oversized reservation" to "oversized",
        "1002 download Oversized reservation" to "oversized",
        "1002 stream commit Reservation exceeded" to "exceeded",
        "1002 readback Unknown mapping" to "unmapped",
        "1002 allocation No usable stream buffer" to "no_buffer",
        "1003 surface format No usable swapchain format" to "no_format",
        "1003 swapchain images No presentation images" to "no_images"
    )

    private val gpuContextReasons = setOf("native", "unknown", "restore")

    private fun gpuDetail(body: String, reason: String): String? {
        val match = gpuSite.matchEntire(body) ?: return null
        val (fault, stage, code) = match.destructured
        val kind = gpuReasons[fault] ?: return null
        if (stage !in gpuStages || (reason != kind && reason !in gpuContextReasons)) return null
        val result = code.toIntOrNull() ?: return null
        val detail = when {
            // Guard can report non-Vulkan failures. Never interpret errno as VkResult.
            kind == "host" -> kind
            kind == "allocation" || kind == "runtime" || kind == "vk_init" ->
                if (result == 0) kind else return null
            result != 0 -> {
                val expected = when (result) {
                    -4 -> "vk_lost"
                    -1, -2 -> "vk_capacity"
                    else -> "driver"
                }
                if (kind != expected) return null
                "vk=$result"
            }
            kind == "driver" && body.endsWith(" result=0 Driver returned a null pipeline") -> "null_handle"
            kind == "driver" && (body.endsWith(" result=0 Missing shader module") ||
                body.endsWith(" result=0 Required shader unavailable")) -> "missing_shader"
            else -> zeroResults["$fault $stage " + body.substringAfter(" result=0 ")] ?: return null
        }
        return stage.lowercase().replace(' ', '_').replace('-', '_') + " " + detail
    }

    private val eventCode = Regex("""[A-Za-z0-9_.]{1,32}\.(?:Error|Critical)\.[0-9]{1,6}""")

    // Recheck the private retry file before sharing or sending, including after an upgrade.
    private fun validStoredField(key: String, value: JsonPrimitive): Boolean {
        val text = value.content
        return when (key) {
            "id", "build", "game", "reason" -> true // already compared to the archive
            "variant" -> value.isString && (text == "main" || text == "solo")
            "versionCode", "androidApi", "ramMiB", "seconds" ->
                !value.isString && text.toLongOrNull()?.let { it >= 0 } == true
            "model", "VK_DRIVER", "VK_DEVICE", "VK_VERSION" -> value.isString && safe.matches(text)
            "Core_UseCpuJit", "Renderer_UseShaderJit", "Renderer_DynamicResolution" ->
                value.isString && text in listOf("true", "false", "0", "1")
            "Renderer_UseResolutionFactor" -> value.isString && scale.matches(text)
            "events" -> value.isString && text.split(',', limit = 17).let {
                it.size <= 16 && it.all(eventCode::matches)
            }
            else -> false
        }
    }

    // Last logged access is context only. Only a matching exception establishes guestFault.
    private fun diagnostics(reason: String, tail: String): JsonObject = buildJsonObject {
        val guest = reason == "core" || reason == "native"
        val gpu = reason in gpuReasons.values || reason in gpuContextReasons
        if (!guest && !gpu) return@buildJsonObject
        var access: MatchResult? = null
        var remaining = 0
        var exceptionSeen = false
        var displaySeen = false
        for (line in tail.lineSequence()) {
            if (line.length > 800) {
                remaining = 0
                continue
            }
            if (gpu && !displaySeen && line.contains("Display fallback screen=")) {
                displaySite.matchEntire(line)?.destructured?.let { (screen, cause) ->
                    displaySeen = true
                    put("displayFallback", "$screen $cause")
                }
            }
            if (gpu && line.contains("] Render.Vulkan <Critical> ")) {
                gpuDetail(line, reason)?.let { put("gpuFault", it) }
            }
            if (reason == "restore" && line.contains("[GP-Restore]")) {
                val (phase, cause, revision) = restoreSite.matchEntire(line)?.destructured ?: continue
                put("restoreFault", "$phase $cause $revision")
            }
            if (!guest || exceptionSeen) continue
            if (line.startsWith('[')) remaining = 0
            if (line.contains("] HW.Memory <Error> ")) {
                access = memorySite.matchEntire(line)?.takeIf {
                    (it.groupValues[1] == "Write") == line.substringBefore(" @ ").contains(" 0x")
                }
            } else if (line.contains("] Core <Critical> ")) {
                val site = exceptionSite.matchEntire(line) ?: continue
                // New reports carry the exact access in the accepted exception record.
                // Only legacy reports need the preceding HW.Memory line.
                if (site.groupValues[1].isNotEmpty()) access = site
                remaining = 3 // optional thread and process lines, then exception type
            } else if (remaining > 0) {
                remaining--
                if (!line.startsWith("Exception Type: ")) continue
                val type = line.removePrefix("Exception Type: ")
                if (type in listOf("Break", "Data Abort", "Prefetch Abort", "Undefined Instruction",
                        "Unmapped Read", "Unmapped Write")) put("guestException", type)
                if (reason == "core" && type == "Break" && access != null) {
                    put("lastGuestAccess", access.summary())
                }
                if (reason == "core" && access != null && type == "Unmapped " + access.groupValues[1]) {
                    put("guestFault", access.summary())
                }
                exceptionSeen = true
                if (!gpu) break
            }
        }
        if (access != null && reason == "native") {
            put("lastGuestAccess", access.summary())
        }
    }

    private fun MatchResult.summary(): String {
        val (op, bits, address, pc) = destructured
        return "$op$bits @ $address PC $pc"
    }

    fun prepare(file: File, model: String, sdk: Int, ram: Long, variant: String): Draft? {
        if (file.length() !in 1L..530000L) return null
        val text = file.readText()
        if ("\n\n" !in text || !text.startsWith("[Compat1] ")) return null
        val header = text.substringBefore("\n\n").lines()
        val reason = reasons[header.first().removePrefix("[Compat1] ")] ?: "unknown"
        fun field(name: String) = header.firstOrNull { it.startsWith("$name=") }?.substringAfter('=')
        val game = field("title")?.takeIf { it.matches(Regex("[0-9A-F]{16}")) } ?: return null
        val build = field("version")?.takeIf { it.matches(Regex("[a-zA-Z0-9._+-]{1,96}")) } ?: return null
        // Each local archive gets an unrelated, retry-stable ID. No stable device identifier.
        val id = UUID.nameUUIDFromBytes(file.name.toByteArray()).toString()
        val submission = File(file.parentFile, file.name + ".submission")
        val log = text.substringAfter("\n\n")
        val last = log.lastIndexOf("[RF-Draw] title=")
        val verified = field("sessionVerified") == "1"
        val sessionTail = when {
            last < 0 -> log
            log.startsWith("[RF-Draw] title=$game ", last) -> log.substring(last)
            else -> ""
        }
        val details = buildJsonObject {
            if (verified && sessionTail.isNotEmpty()) {
                diagnostics(reason, sessionTail).forEach { (name, value) -> put(name, value) }
                field("updatedInstall")?.toBooleanStrictOrNull()?.let { put("updatedInstall", it) }
                if (reason == "native") {
                    field("nativeStatus")?.toIntOrNull()?.takeIf { it in 1..31 }?.let { put("nativeStatus", it) }
                }
                CrashContext.details(header, sessionTail).forEach { (name, value) -> put(name, value) }
            }
        }
        if (submission.exists()) {
            if (submission.length() !in 1L..(MAX_REPORT_BYTES + 8L)) return null
            val stored = submission.readText()
            val json = stored.substringAfter('\n')
            val state = stored.substringBefore('\n')
            if (state != "pending" && state != "sent") return null
            val parsed = runCatching { Json.parseToJsonElement(json) }.getOrNull() as? JsonObject ?: return null
            if (parsed["id"] != JsonPrimitive(id) || parsed["game"] != JsonPrimitive(game) ||
                parsed["build"] != JsonPrimitive(build) || parsed["reason"] != JsonPrimitive(reason) ||
                parsed.toString() != json || json.toByteArray().size > MAX_REPORT_BYTES ||
                parsed.any { (key, value) ->
                    details[key] != value && (value !is JsonPrimitive || !validStoredField(key, value))
                }
            ) return null
            return Draft(id, reason, json, file, state == "sent")
        }
        // Old recovered reports cannot establish a session boundary even if
        // the OS now supplies a trustworthy duration for the preceding process.
        val legacy = reason !in setOf("java", "native", "anr", "memory", "stop", "unknown") &&
            field("logOffset") == null && field("elapsedMs") != null &&
            last >= 0 && last == log.indexOf("[RF-Draw] title=")
        val tail = if (verified || legacy) sessionTail else ""
        // Keep the newest unique sites per severity with bounded memory.
        val errors = linkedSetOf<String>()
        val critical = linkedSetOf<String>()
        for (line in tail.lineSequence()) {
            val parts = site.find(line)?.groupValues ?: continue
            if (parts[1] !in CrashContext.modules) continue
            val bucket = if (parts[2] == "Critical") critical else errors
            val code = "${parts[1]}.${parts[2]}.${parts[3]}"
            bucket.remove(code)
            bucket.add(code)
            if (bucket.size > 16) bucket.remove(bucket.first())
        }
        val events = (errors.toList().takeLast(16 - critical.size) + critical).joinToString(",")
        val json = buildJsonObject {
            put("id", id)
            put("build", build)
            put("variant", variant)
            put("game", game)
            put("reason", reason)
            field("versionCode")?.toIntOrNull()?.takeIf { it > 0 }?.let { put("versionCode", it) }
            put("androidApi", field("androidApi")?.toIntOrNull() ?: sdk)
            put("ramMiB", field("ramMiB")?.toLongOrNull() ?: ram)
            put("model", (field("model") ?: model).takeIf(safe::matches) ?: "unknown")
            field("elapsedMs")?.toLongOrNull()?.takeIf { it >= 0 }?.let { put("seconds", it / 1000) }
            for (name in listOf("VK_DRIVER", "VK_DEVICE", "VK_VERSION")) {
                field(name)?.takeIf(safe::matches)?.let { put(name, it) }
            }
            for (name in listOf("Core_UseCpuJit", "Renderer_UseShaderJit", "Renderer_DynamicResolution")) {
                field(name)?.takeIf { it in listOf("true", "false", "0", "1") }?.let { put(name, it) }
            }
            field("Renderer_UseResolutionFactor")?.takeIf(scale::matches)?.let {
                put("Renderer_UseResolutionFactor", it)
            }
            if (events.isNotEmpty()) put("events", events)
        }
        val payload = JsonObject(json + details).toString()
        check(payload.toByteArray().size <= MAX_REPORT_BYTES)
        return Draft(id, reason, payload, file, false)
    }

    // Only written after explicit confirmation. Retrying must send the exact
    // previewed payload, including for pre-1.1 archives after an OS upgrade.
    @Synchronized
    internal fun record(draft: Draft, received: Boolean) {
        check(draft.file.isFile)
        val temp = File.createTempFile("feedback-", ".tmp", draft.file.parentFile)
        try {
            FileOutputStream(temp).use {
                it.write(((if (received) "sent\n" else "pending\n") + draft.json).toByteArray())
                it.fd.sync()
            }
            Files.move(temp.toPath(), draft.submission.toPath(), StandardCopyOption.ATOMIC_MOVE,
                StandardCopyOption.REPLACE_EXISTING)
            if (!draft.file.exists()) draft.submission.delete()
        } finally {
            temp.delete()
        }
    }

    internal fun classify(status: Int, receipt: String?, id: String) = when {
        status == 201 && receipt == id -> Result.SENT
        status == 409 -> Result.CONFLICT
        status == 429 -> Result.LIMITED
        status in listOf(400, 413, 415, 422) -> Result.INVALID
        else -> Result.FAILED
    }

    fun send(endpoint: String, draft: Draft): Result {
        val url = URL(endpoint)
        require(url.protocol == "https" && url.userInfo == null && url.path == "/v1/report")
        val bytes = draft.json.toByteArray()
        require(bytes.size <= MAX_REPORT_BYTES)
        if (draft.sent) return Result.SENT
        if (draft.submission.exists()) {
            val prior = draft.submission.readText()
            if (prior == "sent\n" + draft.json) return Result.SENT
            if (prior != "pending\n" + draft.json) return Result.CONFLICT
        } else {
            record(draft, false)
        }
        val connection = url.openConnection() as HttpsURLConnection
        return try {
            connection.instanceFollowRedirects = false
            connection.useCaches = false
            connection.connectTimeout = 6000
            connection.readTimeout = 8000
            connection.requestMethod = "POST"
            connection.doOutput = true
            connection.setRequestProperty("Content-Type", "application/json")
            connection.setFixedLengthStreamingMode(bytes.size)
            connection.outputStream.use { it.write(bytes) }
            val result = classify(connection.responseCode, connection.getHeaderField("X-GP-Receipt"), draft.id)
            if (result == Result.SENT) runCatching { record(draft, true) }
            result
        } finally {
            connection.disconnect()
        }
    }
}
