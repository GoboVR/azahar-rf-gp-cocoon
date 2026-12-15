// Licensed under GPLv3 or any later version
package org.citra.citra_emu.overlay

import java.io.File
import java.io.InputStream
import java.nio.file.Files
import java.nio.file.StandardCopyOption

internal object BezelFiles {
    private val landscape = listOf("original", "single_screen", "large_screen", "side_screen",
        "hybrid_screen", "custom_layout")
    private val portrait = listOf("portrait_top", "portrait_custom", "portrait_original")

    fun layout(vertical: Boolean, option: Int): String =
        (if (vertical) portrait else landscape).getOrNull(option) ?: "other"

    fun safe(name: String): Boolean = name.isNotBlank() && name.length <= 120 &&
        name != "." && name != ".." && name.none { it == '/' || it == '\\' || it.code < 32 }

    data class Target(val dir: File, val id: String, val name: String) {
        val default = File(dir, "default.png")
        val game = File(dir, "game/$id.png")
        fun group(key: String): File {
            require(safe(key))
            return File(dir, "group/$key.png")
        }
        fun groups(): List<File> = File(dir, "group").listFiles().orEmpty()
            .filter { it.isFile && it.extension.equals("png", true) && safe(it.nameWithoutExtension) }
            .sortedBy { it.name }

        fun select(preferred: String?): File? {
            if (preferred == "default") return default.takeIf { it.isFile }
            if (preferred != null && preferred.startsWith("group:")) {
                val key = preferred.substringAfter(':')
                if (safe(key)) {
                    group(key).takeIf { it.isFile }?.let { return it }
                    groups().firstOrNull { it.nameWithoutExtension == key }?.let { return it }
                }
                return default.takeIf { it.isFile }
            }
            if (game.isFile) return game
            if (safe(name)) {
                val legacy = File(dir, "game/$name.png")
                if (legacy.isFile) return legacy
            }
            for (file in groups()) {
                val names = sidecar(file, "txt")
                if (!names.isFile || names.length() !in 1..1048576) continue
                if (names.useLines { lines ->
                        lines.any { line ->
                            val item = line.trim().removePrefix("\uFEFF")
                            item.equals(id, true) || (name.isNotBlank() && item == name)
                        }
                    }) return file
            }
            return default.takeIf { it.isFile }
        }
    }

    fun sidecar(png: File, extension: String) = File(png.parentFile, png.nameWithoutExtension + "." + extension)

    // The old INI belongs to the old image, even when their sizes are identical.
    // Keep a unique backup and restore it if publishing the tested PNG fails.
    fun publishPng(png: File, reuse: Boolean, publish: () -> Unit): File? {
        val ini = sidecar(png, "ini")
        val backup = if (!reuse && ini.isFile) {
            val file = File.createTempFile("old-" + png.nameWithoutExtension.take(32) + "-", ".ini.bak", png.parentFile)
            Files.move(ini.toPath(), file.toPath(), StandardCopyOption.REPLACE_EXISTING)
            file
        } else null
        try {
            publish()
        } catch (e: Exception) {
            if (backup != null && !ini.exists()) Files.move(backup.toPath(), ini.toPath())
            throw e
        }
        return backup
    }

    fun sample(width: Int, height: Int, budget: Long): Int {
        require(width in 1..16384 && height in 1..16384 && budget > 0)
        var factor = 1
        while ((width + factor - 1L) / factor * ((height + factor - 1L) / factor) > budget) {
            factor *= 2
        }
        return factor
    }

    fun coordinates(ini: String, vertical: Boolean, width: Int, height: Int): IntArray? {
        val prefix = if (vertical) "PORTRAIT_" else "LANDSCAPE_"
        val fields = mutableMapOf<String, Int>()
        for (line in ini.lineSequence()) {
            val key = line.substringBefore('=').trim().removePrefix("\uFEFF").uppercase()
            if (!key.startsWith(prefix)) continue
            val value = line.substringAfter('=', "").substringBefore(';').substringBefore('#').trim()
            fields[key.removePrefix(prefix)] = value.toIntOrNull() ?: continue
        }
        val out = intArrayOf(fields["CANVAS_WIDTH"] ?: width, fields["CANVAS_HEIGHT"] ?: height,
            0, 0, 0, 0, 0, 0, 0, 0)
        if (out[0] !in 1..16384 || out[1] !in 1..16384) return null
        for ((idx, screen) in listOf("TOP", "BOTTOM").withIndex()) {
            val p = 2 + idx * 4
            listOf("X","Y","WIDTH","HEIGHT").forEachIndexed { i, field ->
                out[p + i] = fields[screen + "_" + field] ?: return null
            }
            for (axis in 0..1) {
                val length = out[p + axis + 2]
                if (length !in 1..out[axis] || out[p + axis] !in 0..(out[axis] - length)) return null
            }
        }
        return out
    }

    fun copyLimited(input: InputStream, file: File, max: Int) {
        file.outputStream().use { out ->
            val buf = ByteArray(32768)
            var size = 0
            while (true) {
                val n = input.read(buf)
                if (n == -1) break
                require(n in 1..(max - size))
                out.write(buf, 0, n)
                size += n
            }
            require(size > 0)
            out.fd.sync()
        }
    }
}
