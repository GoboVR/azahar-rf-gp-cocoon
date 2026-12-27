// Licensed under GPLv3 or any later version
package org.citra.citra_emu.utils

import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.io.InputStream
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.util.UUID

/** Private, bounded snapshots. Never perform file operations from a fatal signal handler. */
internal class CrashArchive(private val dir: File) {
    private val marker = File(dir, "running")
    private var active: String? = null
    private var startedNs = 0L

    data class Device(val versionCode: Int, val api: Int, val ramMiB: Long, val model: String,
                      val updatedInstall: Boolean? = null)
    data class Exit(val reason: String, val timestamp: Long, val nativeStatus: Int? = null)

    @Synchronized
    fun begin(title: Long, version: String, pid: Int = 0, device: Device? = null, offset: Long = 0): String {
        dir.mkdirs()
        val id = "${System.currentTimeMillis()}-${UUID.randomUUID()}"
        val snapshot = if (device == null) "" else buildString {
            appendLine("versionCode=${device.versionCode}")
            device.updatedInstall?.let { appendLine("updatedInstall=$it") }
            appendLine("androidApi=${device.api}")
            appendLine("ramMiB=${device.ramMiB}")
            val model = device.model.takeIf { it.matches(Regex("[A-Za-z0-9 ._()+-]{1,96}")) }
            appendLine("model=${model ?: "unknown"}")
            appendLine("logOffset=${offset.coerceAtLeast(0)}")
        }
        publish(marker) {
            it.write(("session=$id\nversion=$version\ntitle=%016X\npid=$pid\n$snapshot".format(title)).toByteArray())
        }
        active = id
        startedNs = System.nanoTime()
        return id
    }

    @Synchronized
    fun recover(
        classify: (Int, Long) -> Exit? = { _, _ -> null },
        open: () -> InputStream?
    ) {
        if (active != null || !marker.isFile) return
        val info = marker.readText()
        val pid = info.lineSequence().firstOrNull { it.startsWith("pid=") }
            ?.substringAfter('=')?.toIntOrNull()
        val start = info.substringAfter("session=", "").substringBefore('-').toLongOrNull()
        val reason = if (pid != null && pid > 0 && start != null) {
            runCatching { classify(pid, start) }.getOrNull()
        } else null
        val elapsed = if (start != null && reason != null && reason.timestamp >= start &&
            reason.timestamp <= System.currentTimeMillis()) reason.timestamp - start else null
        save(reason?.reason ?: "interrupted (cause unknown)", open, elapsed, recovered = true,
            nativeStatus = reason?.nativeStatus)
    }

    @Synchronized
    fun finish(id: String, error: Int, open: () -> InputStream?) {
        if (id != active) return
        active = null
        if (error == 0) {
            marker.delete()
            return
        }
        save(when (error) {
            1001 -> "Vulkan device lost"
            1002 -> "Vulkan capacity or allocation failure"
            1003 -> "graphics driver error"
            1004 -> "Vulkan initialization failed"
            1005 -> "host memory allocation failed"
            1006 -> "host system error"
            1007 -> "emulation runtime error"
            1101 -> "savestate restore failed after teardown"
            1102 -> "fatal emulation core error"
            else -> "unclassified error $error"
        }, open, (System.nanoTime() - startedNs) / 1_000_000)
    }

    @Synchronized
    fun reports(): List<File> = dir.listFiles().orEmpty()
        .filter { it.isFile && it.name.startsWith("compat-") && it.extension == "txt" }
        .sortedByDescending { it.lastModified() }

    private fun save(
        reason: String,
        open: () -> InputStream?,
        elapsedMs: Long? = null,
        recovered: Boolean = false,
        nativeStatus: Int? = null
    ) {
        val info = marker.readText()
        val report = File(dir, "compat-${System.currentTimeMillis()}-${UUID.randomUUID()}.txt")
        val offset = info.lineSequence().firstOrNull { it.startsWith("logOffset=") }
            ?.substringAfter('=')?.toLongOrNull()
        val windows = runCatching { open()?.use { readWindows(it, offset ?: 0L) } }.getOrNull()
        val tail = windows?.tail
        val context = when {
            windows == null -> ""
            offset != null -> sessionContext(info, windows)
            !recovered && tail != null && tail.size < TAIL -> launchContext(info, tail.decodeToString())
            else -> ""
        }
        publish(report) {
            it.write(("[Compat1] $reason\n$info").toByteArray())
            if (reason == "native crash" && nativeStatus != null && nativeStatus in 1..31) {
                it.write("nativeStatus=$nativeStatus\n".toByteArray())
            }
            if (elapsedMs != null) it.write("elapsedMs=$elapsedMs\n".toByteArray())
            it.write((context + "\n").toByteArray())
            it.write(tail?.takeIf { bytes -> bytes.isNotEmpty() }
                ?: "No flushed log available.\n".toByteArray())
        }
        marker.delete()
        reports().filter { it != report }.drop(2).forEach {
            if (it.delete()) File(dir, it.name + ".submission").delete()
        }
    }

    // Require the per-launch token even when the same game is started twice.
    private fun sessionContext(info: String, windows: Windows): String {
        val id = info.substringAfter("session=").substringBefore('\n')
        val title = info.substringAfter("\ntitle=").substringBefore('\n')
        val head = windows.head.decodeToString()
        val tag = "[GP-Session] $id"
        val index = head.lastIndexOf(tag)
        if (index < 0 || head.lastIndexOf("[GP-Session]") != index) return ""
        val current = head.substring(index)
        val launch = "[RF-Draw] title="
        val draw = current.indexOf(launch)
        if (draw < 0 || draw != current.lastIndexOf(launch) ||
            !current.startsWith("$launch$title ", draw)) return ""
        val end = windows.tail.decodeToString()
        val lastTag = end.lastIndexOf("[GP-Session]")
        if (lastTag >= 0 && !end.startsWith(tag, lastTag)) return ""
        val lastDraw = end.lastIndexOf(launch)
        if (lastDraw >= 0 && !end.startsWith("$launch$title ", lastDraw)) return ""
        return "sessionVerified=1\n" + launchContext(info, current) + CrashContext.startup(current)
    }

    private fun launchContext(info: String, text: String): String {
        val title = info.substringAfter("\ntitle=", "").substringBefore('\n')
        val launch = "[RF-Draw] title="
        val start = text.indexOf(launch)
        if (title.isEmpty() || start < 0 || start != text.lastIndexOf(launch) ||
            !text.startsWith("$launch$title ", start)) return ""
        val fields = Regex(
            """: (Core_UseCpuJit|Renderer_UseShaderJit|Renderer_UseResolutionFactor|""" +
                """Renderer_DynamicResolution|VK_DRIVER|VK_DEVICE|VK_VERSION): ([\w .()+-]{1,96})\r?$""",
            RegexOption.MULTILINE
        )
        return buildString {
            fields.findAll(text, start).take(7).forEach {
                append(it.groupValues[1]).append('=').appendLine(it.groupValues[2].trim())
            }
        }
    }

    private fun publish(dest: File, write: (FileOutputStream) -> Unit) {
        val tmp = File.createTempFile("session-", ".tmp", dir)
        try {
            FileOutputStream(tmp).use { write(it); it.fd.sync() }
            Files.move(tmp.toPath(), dest.toPath(), StandardCopyOption.ATOMIC_MOVE,
                StandardCopyOption.REPLACE_EXISTING)
        } finally {
            tmp.delete()
        }
    }

    private data class Windows(val head: ByteArray, val tail: ByteArray)

    // Regular files skip the middle. Pipes and document providers use one bounded pass.
    private fun readWindows(input: InputStream, offset: Long): Windows {
        val channel = (input as? FileInputStream)?.channel
        val end = runCatching { channel?.size() }.getOrNull()
        val start = if (end != null && offset > end) 0L else offset
        val seekable = channel != null && end != null && end > 0 &&
            runCatching { channel.position(start) }.isSuccess
        val head = ByteArray(HEAD)
        var length = 0
        var cursor = if (seekable) start else 0L
        val ring = ByteArray(TAIL)
        var pos = 0
        var full = false
        while (true) {
            if (seekable && length == HEAD && end!! - TAIL > cursor) {
                cursor = end - TAIL
                channel!!.position(cursor)
                pos = 0
                full = false
            }
            val count = input.read(ring, pos, minOf(64 * 1024, TAIL - pos))
            if (count <= 0) break
            val skip = (start - cursor).coerceIn(0L, count.toLong()).toInt()
            val copy = minOf(HEAD - length, count - skip)
            if (copy > 0) {
                ring.copyInto(head, length, pos + skip, pos + skip + copy)
                length += copy
            }
            cursor += count
            pos += count
            if (pos == TAIL) {
                pos = 0
                full = true
            }
        }
        val tail = if (!full) ring.copyOf(pos) else if (pos == 0) ring
            else ring.copyOfRange(pos, TAIL) + ring.copyOfRange(0, pos)
        return Windows(head.copyOf(length), tail)
    }

    private companion object {
        const val HEAD = 256 * 1024
        const val TAIL = 512 * 1024
    }
}
