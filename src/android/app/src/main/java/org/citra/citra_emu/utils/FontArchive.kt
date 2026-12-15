// Licensed under GPLv3 or any later version
package org.citra.citra_emu.utils

import java.nio.ByteBuffer
import java.nio.ByteOrder

/** Read only the shared-font entry from a plain NAND font title. No NAND mounting or writes. */
internal object FontArchive {
    const val MAX = 0x332000
    private val names = listOf("cbf_std", "cbf_zh-Hans-CN", "cbf_ko-Hang-KR", "cbf_zh-Hant-TW")

    fun extract(bytes: ByteArray, region: Int): ByteArray? = try {
        val data = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN)
        require(data.getInt(0x100) == 0x4843434e && data.get(0x18f).toInt() and 4 != 0)
        val start = data.getInt(0x1b0) * 512L + 4096L
        val end = start - 4096L + data.getInt(0x1b4) * 512L
        require(start >= 4608 && end in (start + 40)..bytes.size.toLong())
        val root = start.toInt()
        fun u(at: Int, max: Int = end.toInt() - root): Int =
            data.getInt(at).also { require(it in 0..max) }
        require(u(root) == 40)
        val dir = root + u(root + 12)
        val table = root + u(root + 28)
        val tableEnd = table + u(root + 32)
        val payload = root + u(root + 36)
        require(dir + 24 <= table && tableEnd <= payload)
        var next = data.getInt(dir + 12)
        var found: ByteArray? = null
        repeat(32) {
            if (next == -1 || found != null) return@repeat
            require(next in 0..(tableEnd - table - 32))
            val p = table + next
            val nameSize = u(p + 28, 128)
            require(p + 32 + nameSize <= tableEnd && nameSize % 2 == 0)
            val name = String(bytes, p + 32, nameSize, Charsets.UTF_16LE)
            if (name == names[region - 1] + ".bcfnt.lz" || name == "cbf_std.bcfnt.lz") {
                val offset = data.getLong(p + 8)
                val length = data.getLong(p + 16)
                require(offset in 0..(end - payload) && length in 4..(end - payload - offset))
                val pos = payload + offset.toInt()
                val font = expand(bytes, pos, pos + length.toInt())
                found = ByteArray(font.size + 128).also {
                    it[0] = 2
                    it[4] = region.toByte()
                    font.copyInto(it, 128)
                }
            }
            next = data.getInt(p + 4)
        }
        found
    } catch (_: RuntimeException) {
        null
    }

    private fun expand(input: ByteArray, from: Int, end: Int): ByteArray {
        var at = from
        fun byte(): Int {
            require(at < end)
            return input[at++].toInt() and 255
        }
        require(byte() == 0x11)
        var size = byte() or (byte() shl 8) or (byte() shl 16)
        if (size == 0) size = byte() or (byte() shl 8) or (byte() shl 16) or (byte() shl 24)
        require(size in 20..(MAX - 128))
        val out = ByteArray(size)
        var pos = 0
        while (pos < size) {
            val flags = byte()
            for (bit in 7 downTo 0) {
                if (pos == size) break
                if (flags and (1 shl bit) == 0) {
                    out[pos++] = byte().toByte()
                    continue
                }
                var word = byte()
                val length = when (word ushr 4) {
                    0 -> {
                        word = (word shl 8) or byte()
                        (word ushr 4) + 17
                    }
                    1 -> {
                        word = ((word and 15) shl 16) or (byte() shl 8) or byte()
                        (word ushr 4) + 273
                    }
                    else -> (word ushr 4) + 1
                }
                val distance = ((word and 15) shl 8) + byte() + 1
                require(distance <= pos && length <= size - pos)
                repeat(length) {
                    out[pos] = out[pos - distance]
                    pos++
                }
            }
        }
        return out
    }
}
