// Licensed under GPLv3 or any later version. See LICENSE.txt.
package org.citra.citra_emu.features.input

import org.citra.citra_emu.NativeLibrary.ButtonType

/** Only the completing press belongs to a shortcut. Never delay normal gameplay input. */
internal class QuickStateKeys(private val trigger: (Int) -> Unit) {
    companion object {
        const val PREFIX = "engine:gpquick,keys:"
        const val TOUCH_PREFIX = "engine:gpquick,touch:"
        const val MAX_KEYS = 4

        fun decode(text: String): Input {
            val virtual = text.startsWith(TOUCH_PREFIX)
            if ((!virtual && !text.startsWith(PREFIX)) || text.length > 64) return Input()
            val prefix = if (virtual) TOUCH_PREFIX else PREFIX
            val keys = text.removePrefix(prefix).split('+').map { it.toIntOrNull() ?: return Input() }
            if (keys.size > MAX_KEYS || keys.distinct().size != keys.size) return Input()
            if (virtual) {
                if (!validTouch(keys)) return Input()
            } else if (keys.any { !allowed(it) || PadRules.canonical(it) != it }) return Input()
            return Input(shortcut = keys, virtual = virtual)
        }

        // One thumb on a diagonal must never count as two shortcut keys.
        fun validTouch(keys: Collection<Int>) = keys.size in 2..MAX_KEYS &&
            keys.all { it in PadRules.buttons } &&
            keys.count { it in ButtonType.DPAD_UP..ButtonType.DPAD_RIGHT } <= 1

        fun allowed(code: Int) = code in -128..-1 || (code in 1..65535 && code != 4)

        // A single save on L must never run on the way to a load on L + R.
        fun ambiguous(a: List<Int>, b: List<Int>) = a.isNotEmpty() && b.isNotEmpty() &&
            (a.containsAll(b) || b.containsAll(a))
    }

    private class Held {
        val sources = mutableMapOf<Int, Int?>()
        val signals get() = sources.keys
        val consumed = mutableSetOf<Int>()
        val paused = mutableSetOf<Int>()
        fun down(key: Int) = key !in paused && signals.any { PadRules.canonical(it) == key }
    }

    // null identifies the on-screen controls. Android device IDs can be negative.
    private val devices = mutableMapOf<Int?, Held>()
    private var saveBinding: Input? = null
    private var loadBinding: Input? = null
    var conflict = false
        private set

    // Compare effective mappings, including old single-button game overrides.
    fun configure(nextSave: Input?, nextLoad: Input?): Boolean {
        if (saveBinding == nextSave && loadBinding == nextLoad) return false
        devices.clear()
        saveBinding = nextSave
        loadBinding = nextLoad
        conflict = if (nextSave?.virtual == true && nextLoad?.virtual == true) {
            ambiguous(nextSave.shortcut, nextLoad.shortcut)
        } else {
            ambiguous(nextSave?.physicalKeys().orEmpty(), nextLoad?.physicalKeys().orEmpty())
        }
        return conflict
    }

    fun reset() {
        // Android replays the current axis position after a drawer or focus change.
        devices.values.removeAll { held ->
            held.signals.removeAll { it >= 0 }
            held.consumed.clear()
            held.paused.clear()
            held.signals.mapTo(held.paused, PadRules::canonical)
            held.signals.isEmpty()
        }
    }

    // An Android motion event is a single snapshot. Drop all previous directions
    // that are now up before any new direction can complete a chord.
    fun releaseAxes(event: android.view.MotionEvent) {
        val held = devices[event.deviceId] ?: return
        val device = event.device ?: return
        held.signals.removeAll { code ->
            if (code >= 0) return@removeAll false
            val axis = PadRules.axisId(code)
            val value = GamepadHelper.scaleAxis(device, axis, event.getAxisValue(axis))
            value * PadRules.direction(code) < 0.35f
        }
        held.paused.removeAll { key -> held.signals.none { PadRules.canonical(it) == key } }
        held.consumed.removeAll { !held.down(it) }
        if (held.signals.isEmpty()) devices.remove(event.deviceId)
    }

    fun removeDevice(id: Int) { devices.remove(id) }

    fun resetTouch() { devices.remove(null) }

    fun input(device: Int?, raw: Int, down: Boolean, pointerId: Int? = null): Boolean {
        val touch = device == null
        val save = saveBinding?.takeIf { it.virtual == touch }?.shortcut.orEmpty()
        val load = loadBinding?.takeIf { it.virtual == touch }?.shortcut.orEmpty()
        if (conflict || (save.isEmpty() && load.isEmpty())) return false
        val key = PadRules.canonical(raw)
        if (key !in save && key !in load) return false
        if (!down) {
            val held = devices[device] ?: return false
            held.signals.remove(raw)
            if (held.signals.isEmpty()) devices.remove(device)
            val consumed = key in held.consumed
            if (held.signals.none { PadRules.canonical(it) == key }) {
                held.consumed.remove(key)
                held.paused.remove(key)
            }
            return consumed
        }
        // Sliding across adjacent controls must not accidentally overwrite a save.
        if (touch && pointerId == null) return devices[device]?.consumed?.contains(key) == true
        val held = devices.getOrPut(device) { Held() }
        // Overlapping overlay controls can report the same touch for multiple buttons.
        if (touch && pointerId in held.sources.values) return key in held.consumed
        val alreadyDown = held.down(key)
        held.sources[raw] = pointerId
        if (alreadyDown || key in held.paused) return key in held.consumed

        val saving = save.isNotEmpty() && save.all { held.down(it) }
        val loading = load.isNotEmpty() && load.all { held.down(it) }
        if (saving == loading) return false
        if (key !in (if (saving) save else load)) return false
        held.consumed.add(key)
        trigger(if (saving) Hotkey.QUICKSAVE.button else Hotkey.QUICKLOAD.button)
        return true
    }

    fun axis(device: Int, raw: Int, magnitude: Float): Boolean = when {
        magnitude > 0.5f -> input(device, raw, true)
        magnitude < 0.35f -> input(device, raw, false)
        else -> devices[device]?.consumed?.contains(PadRules.canonical(raw)) == true
    }
}
