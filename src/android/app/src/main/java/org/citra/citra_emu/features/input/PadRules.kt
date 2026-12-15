// Licensed under GPLv3 or any later version. See LICENSE.txt.
package org.citra.citra_emu.features.input

/** Positive codes are Android key/scan codes. Axis directions use disjoint negative codes. */
internal object PadRules {
    const val LIMIT = 32
    const val EMPTY = "v1"
    val buttons = linkedMapOf(
        700 to "A", 701 to "B", 702 to "X", 703 to "Y", 773 to "L", 774 to "R",
        707 to "ZL", 708 to "ZR", 704 to "Start", 705 to "Select",
        709 to "↑", 710 to "↓", 711 to "←", 712 to "→"
    )
    fun axis(id: Int, direction: Int) = -1 - 2 * id - if (direction < 0) 1 else 0
    fun axisId(code: Int) = (-code - 1) / 2
    fun direction(code: Int) = if (code % 2 == 0) -1 else 1

    // Android LTRIGGER/BRAKE and RTRIGGER/GAS often also send BUTTON_L2/R2.
    fun canonical(code: Int) = when (code) {
        axis(17, 1), axis(23, 1) -> 104
        axis(18, 1), axis(22, 1) -> 105
        else -> code
    }

    enum class Mode { HOLD, RAPID, LOCK }
    data class Rule(val source: Int, val mode: Mode, val hz: Int, val targets: List<Int>) {
        init {
            require((source in 1..65535 || source in -128..-1) && source != 4)
            require(canonical(source) == source && hz in 2..15)
            require(targets.isNotEmpty() && targets.all { it in buttons })
            require(targets.distinct().size == targets.size)
        }
    }

    fun encode(rules: List<Rule>): String {
        require(rules.size <= LIMIT && rules.distinctBy { it.source }.size == rules.size)
        return buildString {
            append(EMPTY)
            for (r in rules) {
                append("/${r.source},${r.mode.name},${r.hz},")
                append(r.targets.joinToString(","))
            }
        }
    }

    fun decode(text: String): List<Rule> {
        require(text.length <= 4096)
        val rows = text.split('/')
        require(rows.first() == EMPTY && rows.size <= LIMIT + 1)
        return rows.drop(1).map {
            val fields = it.split(',')
            require(fields.size in 4..(3 + buttons.size))
            Rule(fields[0].toInt(), Mode.valueOf(fields[1]), fields[2].toInt(),
                fields.drop(3).map(String::toInt))
        }.also { require(encode(it) == text) }
    }
}

/**
 * Regular bindings are shared by all controllers. Dispatch one press and one release
 * under the same logical owner, even when the first controller lets go before the last.
 * Enhanced bindings instead track each device in PadRouter (including independent locks).
 */
internal class HeldInputs {
    private class Press(val owner: Int) {
        val devices = hashSetOf(owner)
    }

    private val pressed = mutableMapOf<Int, Press>()

    fun press(code: Int, device: Int): Boolean {
        val held = pressed[code]
        if (held != null) {
            held.devices.add(device)
            return false
        }
        pressed[code] = Press(device)
        return true
    }

    fun release(code: Int, device: Int): Int? {
        val held = pressed[code] ?: return null
        if (!held.devices.remove(device) || held.devices.isNotEmpty()) return null
        pressed.remove(code)
        return held.owner
    }

    fun contains(code: Int, device: Int) = pressed[code]?.devices?.contains(device) == true

    fun containsDevice(device: Int) = pressed.values.any { device in it.devices }

    fun removeDevice(device: Int, onLastRelease: (code: Int, owner: Int) -> Unit) {
        for (code in pressed.keys.toList()) {
            val owner = release(code, device) ?: continue
            onLastRelease(code, owner)
        }
    }

    fun clear() = pressed.clear()
}

/** Main-thread only. Independent owners prevent a rapid-fire release from cancelling a held A. */
internal class PadRouter(
    rules: List<PadRules.Rule>,
    private val send: (Int, Boolean) -> Unit,
    private val schedule: (Runnable, Long) -> Unit,
    private val cancel: (Runnable) -> Unit,
    private val sessionActive: () -> Boolean = { true }
) {
    private val bindings = rules.associateBy { it.source }
    private data class Source(val device: Int, val code: Int, val enhanced: Boolean = false)
    private val active = mutableMapOf<Source, MutableSet<Int>>()
    private val pulses = mutableMapOf<Source, Runnable>()
    private val held = mutableMapOf<Source, List<Int>>()
    private val counts = mutableMapOf<Int, Int>()

    fun maps(code: Int) = PadRules.canonical(code) in bindings

    fun normal(device: Int, code: Int, targets: List<Int>, down: Boolean) {
        set(Source(device, code), if (down) targets else emptyList())
    }

    private fun set(owner: Source, targets: List<Int>) {
        if (targets.isEmpty()) {
            held.remove(owner)?.forEach { button ->
                val count = counts.getValue(button) - 1
                if (count == 0) {
                    counts.remove(button)
                    send(button, false)
                } else counts[button] = count
            }
        } else if (owner !in held) {
            held[owner] = targets
            targets.forEach { button ->
                val count = counts[button] ?: 0
                counts[button] = count + 1
                if (count == 0) send(button, true)
            }
        }
    }

    fun input(device: Int, code: Int, down: Boolean) {
        val rule = bindings[PadRules.canonical(code)] ?: return
        val owner = Source(device, rule.source, enhanced = true)
        if (!down) {
            val signals = active[owner] ?: return
            if (!signals.remove(code) || signals.isNotEmpty()) return
            active.remove(owner)
            pulses.remove(owner)?.let(cancel)
            if (rule.mode != PadRules.Mode.LOCK) set(owner, emptyList())
            return
        }
        val signals = active.getOrPut(owner) { mutableSetOf() }
        if (!signals.add(code) || signals.size > 1) return
        if (rule.mode == PadRules.Mode.LOCK && owner in held) {
            set(owner, emptyList())
            return
        }
        set(owner, rule.targets)
        if (rule.mode == PadRules.Mode.RAPID) {
            val delay = 500L / rule.hz
            val pulse = object : Runnable {
                override fun run() {
                    if (pulses[owner] !== this) return
                    if (!sessionActive()) {
                        reset(release = false)
                        return
                    }
                    set(owner, if (owner in held) emptyList() else rule.targets)
                    schedule(this, delay)
                }
            }
            pulses[owner] = pulse
            schedule(pulse, delay)
        }
    }

    // Locks may outlive the physical press. Pulses may be between two presses.
    // Regular bindings are shared and released separately through HeldInputs.
    fun removeDevice(device: Int) {
        for (owner in active.keys + held.keys + pulses.keys) {
            if (!owner.enhanced || owner.device != device) continue
            pulses.remove(owner)?.let(cancel)
            active.remove(owner)
            set(owner, emptyList())
        }
    }

    fun reset(release: Boolean = true) {
        pulses.values.forEach(cancel)
        pulses.clear()
        active.clear()
        held.clear()
        if (release) counts.keys.forEach { send(it, false) }
        counts.clear()
    }
}
