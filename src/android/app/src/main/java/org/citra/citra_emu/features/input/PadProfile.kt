// Licensed under GPLv3 or any later version. See LICENSE.txt.
package org.citra.citra_emu.features.input

import java.io.InputStream
import java.util.zip.CRC32
import org.citra.citra_emu.features.settings.model.BooleanSetting
import org.citra.citra_emu.features.settings.model.CitraSettings
import org.citra.citra_emu.features.settings.model.InputMappingSetting
import org.citra.citra_emu.features.settings.model.IntListSetting
import org.citra.citra_emu.features.settings.model.StringSetting

/** A snapshot of effective controls only. No preferences, device identifiers or user paths. */
internal class PadProfile private constructor(
    private val bindings: Map<InputMappingSetting, Input>,
    private val combo: List<Int>,
    private val swap: Boolean,
    private val rules: String
) {
    private fun body() = buildString {
        appendLine("GP-PAD-1")
        for ((setting, input) in bindings) {
            appendLine("${setting.key}=${setting.valueToString(input)}")
        }
        appendLine("combo=${combo.joinToString(",")}")
        appendLine("swap=$swap")
        appendLine("rules=$rules")
    }

    fun bytes(): ByteArray {
        val text = body()
        val checksum = CRC32().apply { update(text.toByteArray()) }.value
        return (text + "crc32=$checksum\n").toByteArray()
    }

    fun applyTo(settings: CitraSettings) {
        for ((setting, input) in bindings) settings.setBySettingsContext(setting, input)
        settings.setBySettingsContext(IntListSetting.COMBO_BUTTON_BUTTONS, combo)
        settings.setBySettingsContext(BooleanSetting.SWAP_LEFT_STICK_DPAD, swap)
        settings.setBySettingsContext(StringSetting.GP_PAD, rules)
    }

    companion object {
        fun from(settings: CitraSettings) = PadProfile(
            InputMappingSetting.entries.associateWith { settings.get(it) ?: Input() },
            settings.get(IntListSetting.COMBO_BUTTON_BUTTONS).filter { it != -1 },
            settings.get(BooleanSetting.SWAP_LEFT_STICK_DPAD),
            settings.get(StringSetting.GP_PAD)
        )

        fun read(stream: InputStream): PadProfile {
            val buffer = ByteArray(16385)
            var size = 0
            while (size < buffer.size) {
                val count = stream.read(buffer, size, buffer.size - size)
                if (count < 0) break
                require(count > 0)
                size += count
            }
            require(size < buffer.size)
            val lines = buffer.decodeToString(0, size).lineSequence().iterator()
            require(lines.next() == "GP-PAD-1")
            fun field(name: String): String {
                val line = lines.next()
                require(line.startsWith("$name="))
                return line.substringAfter('=')
            }
            val bindings = InputMappingSetting.entries.associateWith { setting ->
                val value = field(setting.key)
                val input = setting.valueFromString(value)
                if (input.key != null) require(input.key in 1..65535)
                if (input.axis != null) {
                    require(input.axis in 0..63 && (input.direction == 1 || input.direction == -1))
                    require(input.threshold == null || input.threshold in 0f..1f)
                }
                require(setting.valueToString(input) == value)
                input
            }
            val combo = field("combo").let {
                if (it.isEmpty()) emptyList() else it.split(',').map(String::toInt)
            }
            require(combo.distinct() == combo && combo.all { it in PadRules.buttons })
            val swap = field("swap").toBooleanStrict()
            val rules = field("rules")
            PadRules.decode(rules)
            val parsed = PadProfile(bindings, combo, swap, rules)
            // Reject duplicate fields, trailing data and incomplete or damaged documents.
            require(parsed.bytes().contentEquals(buffer.copyOf(size)))
            return parsed
        }
    }
}
