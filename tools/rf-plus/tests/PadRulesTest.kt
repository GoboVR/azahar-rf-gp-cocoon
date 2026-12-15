package org.citra.citra_emu.features.input

import org.citra.citra_emu.features.input.PadRules.Mode
import org.citra.citra_emu.features.input.PadRules.Rule

fun main() {
    val rules = listOf(
        Rule(104, Mode.LOCK, 8, listOf(700, 701)),
        Rule(105, Mode.RAPID, 10, listOf(700)),
        Rule(107, Mode.HOLD, 8, listOf(700, 773)),
        Rule(PadRules.axis(15, -1), Mode.HOLD, 8, listOf(700))
    )
    val text = PadRules.encode(rules)
    check(PadRules.decode(text) == rules)
    check(PadRules.decode("v1").isEmpty())
    for (bad in listOf("v2", "v1/", "$text/104,HOLD,8,700", "v1/96,HOLD,0,700",
        "v1/96,LOCK,8,10005", "v1/96,LOCK,8,700,700", "v1/4,HOLD,8,700",
        "v1/-35,LOCK,8,700", "v1/96,OTHER,8,700", "v1/99,RAPID,999,700", "v1" + "x".repeat(5000))) {
        check(runCatching { PadRules.decode(bad) }.isFailure)
    }
    for (axis in 0..63) for (dir in listOf(-1, 1)) {
        val code = PadRules.axis(axis, dir)
        check(PadRules.direction(code) == dir && PadRules.axisId(code) == axis)
    }

    val events = mutableListOf<Int>()
    val queue = mutableListOf<Runnable>()
    val pad = PadRouter(rules, { b, down -> events.add(if (down) b else -b) },
        { r, ms -> check(ms == 50L); queue.add(r) }, { queue.remove(it) })
    fun expect(vararg buttons: Int) {
        check(events == buttons.toList()) { events.toString() }
        events.clear()
    }
    check(pad.maps(104) && pad.maps(PadRules.axis(23, 1)) && !pad.maps(96))
    pad.normal(1, 96, listOf(700), true)
    pad.input(1, 107, true)
    pad.input(1, 107, true)
    pad.input(2, 107, true)
    expect(700, 773)
    pad.normal(1, 96, emptyList(), false)
    pad.input(1, 107, false)
    expect()
    pad.input(2, 107, false)
    expect(-700, -773)
    for (down in listOf(true, false)) {
        for (signal in listOf(104, 104, PadRules.axis(17, 1), PadRules.axis(23, 1))) {
            pad.input(1, signal, down)
        }
    }
    expect(700, 701)
    pad.input(1, 105, true)
    pad.input(1, 105, true)
    check(queue.size == 1)
    queue.removeAt(0).run()
    expect()
    pad.input(1, 104, true)
    pad.input(1, 104, false)
    expect(-700, -701)
    queue.removeAt(0).run()
    expect(700)
    val late = queue.single()
    pad.input(1, 105, false)
    late.run()
    expect(-700)
    check(queue.isEmpty())
    pad.input(1, 105, true)
    pad.input(1, 104, true)
    pad.input(1, 104, false)
    expect(700, 701)
    val pending = queue.single()
    pad.reset()
    pending.run()
    check(queue.isEmpty())
    check(events.sorted() == listOf(-701, -700))
    events.clear()
    pad.reset()
    pad.input(1, 105, false)
    expect()
    // A second device may report neutral at any time, including before the
    // owner releases. The release must reach the same router entry as the press.
    val held = HeldInputs()
    val axis = PadRules.axis(15, 1)
    fun move(device: Int, code: Int, down: Boolean) {
        if (down) {
            if (held.press(code, device)) pad.normal(device, code, listOf(700), true)
        } else {
            val owner = held.release(code, device) ?: return
            pad.normal(owner, code, emptyList(), false)
        }
    }
    for (code in listOf(axis, 96)) {
        move(1, code, true)
        move(2, code, false)
        move(1, code, false)
        expect(700, -700)
        for (first in listOf(1, 2)) {
            move(1, code, true)
            move(1, code, true)
            move(2, code, true)
            move(first, code, false)
            expect(700)
            check(!held.containsDevice(first) && held.containsDevice(3 - first))
            move(3 - first, code, false)
            expect(-700)
        }
    }
    move(1, axis, true)
    move(2, 96, true)
    move(1, axis, false)
    expect(700)
    move(2, 96, false)
    expect(-700)

    // Disconnect during the off half of rapid fire, then reuse the same device ID.
    pad.input(1, 105, true)
    queue.removeAt(0).run()
    expect(700, -700)
    val offPhase = queue.single()
    pad.removeDevice(1)
    check(queue.isEmpty())
    pad.input(1, 105, true)
    offPhase.run()
    check(queue.size == 1)
    expect(700)
    pad.removeDevice(1)
    check(queue.isEmpty())
    expect(-700)

    // A queued pulse from an ended game must not release or press buttons in a new session.
    var running = true
    val delayed = PadRouter(rules, { b, down -> events.add(if (down) b else -b) },
        { task, _ -> queue.add(task) }, { queue.remove(it) }, { running })
    delayed.input(1, 104, true)
    delayed.input(1, 105, true)
    delayed.input(2, 105, true)
    expect(700, 701)
    running = false
    val stale = queue.toList()
    queue.removeAt(0).run()
    check(queue.isEmpty())
    running = true
    delayed.input(1, 105, true)
    stale.forEach { it.run() }
    expect(700)
    check(queue.size == 1)
    delayed.reset(release = false)
    check(queue.isEmpty())
    expect()
    println("PadRules, device ownership, session teardown and PadRouter checks passed")
}
