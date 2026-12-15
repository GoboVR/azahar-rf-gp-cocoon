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
    data class Draft(val id: String, val reason: String, val json: String, val file: File, val sent: Boolean) {
        val submission get() = File(file.parentFile, file.name + ".submission")
        val prompt get() = !sent && reason !in setOf("unknown", "stop", "memory")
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
        if (submission.exists()) {
            if (submission.length() !in 1L..4120L) return null
            val stored = submission.readText()
            val json = stored.substringAfter('\n')
            val state = stored.substringBefore('\n')
            if (state != "pending" && state != "sent") return null
            val parsed = runCatching { Json.parseToJsonElement(json) }.getOrNull() as? JsonObject ?: return null
            if (parsed["id"] != JsonPrimitive(id) || parsed["game"] != JsonPrimitive(game) ||
                parsed["build"] != JsonPrimitive(build) || parsed["reason"] != JsonPrimitive(reason) ||
                parsed.values.any { it !is JsonPrimitive }) return null
            return Draft(id, reason, json, file, state == "sent")
        }
        val log = text.substringAfter("\n\n")
        val last = log.lastIndexOf("[RF-Draw] title=")
        val verified = field("sessionVerified") == "1"
        // Old recovered reports cannot establish a session boundary even if
        // the OS now supplies a trustworthy duration for the preceding process.
        val legacy = reason !in setOf("java", "native", "anr", "memory", "stop", "unknown") &&
            field("logOffset") == null && field("elapsedMs") != null &&
            last >= 0 && last == log.indexOf("[RF-Draw] title=")
        val tail = when {
            !verified && !legacy -> ""
            last >= 0 && log.startsWith("[RF-Draw] title=$game ", last) -> log.substring(last)
            verified && last < 0 -> log
            else -> ""
        }
        // Keep the newest unique sites per severity with bounded memory.
        val errors = linkedSetOf<String>()
        val critical = linkedSetOf<String>()
        for (line in tail.lineSequence()) {
            val parts = site.find(line)?.groupValues ?: continue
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
        }.toString()
        return Draft(id, reason, json, file, false)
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
        require(bytes.size <= 4096)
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
