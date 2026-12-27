// Licensed under GPLv3 or any later version. See LICENSE.txt.
package org.citra.citra_emu.features.input

import android.content.Context
import android.view.KeyEvent
import android.view.MotionEvent
import org.citra.citra_emu.NativeLibrary
import org.citra.citra_emu.display.ScreenAdjustmentUtil
import org.citra.citra_emu.features.settings.model.BooleanSetting
import org.citra.citra_emu.features.settings.model.CitraSettings
import org.citra.citra_emu.features.settings.model.InputMappingSetting as Binding
import org.citra.citra_emu.features.settings.model.StringSetting

// Compiled by pad_host.py with the real Android event handler and a recording JNI stub.
fun main() {
    val settings = CitraSettings.activeSettings
    val events = NativeLibrary.events
    val axis = Input(axis = 15, direction = 1, threshold = 0.5f)
    var running = true
    var count = 0
    fun expect(vararg values: Int) {
        check(events == values.toList()) { "expected ${values.toList()}, got $events" }
        events.clear()
    }
    fun scenario(enhanced: Boolean, test: GamepadEventHandler.() -> Unit) {
        events.clear()
        running = true
        Binding.entries.forEach { settings.setGlobal(it, Input()) }
        settings.setGlobal(BooleanSetting.SWAP_LEFT_STICK_DPAD, false)
        settings.setGlobal(Binding.BUTTON_A, Input(key = 96))
        settings.setGlobal(StringSetting.GP_PAD, if (enhanced) {
            "v1/104,RAPID,10,701/105,LOCK,8,700"
        } else "v1")
        val pad = GamepadEventHandler(ScreenAdjustmentUtil(), Context()) { running }
        pad.test()
        pad.reset()
        expect()
        count++
    }
    for (enhanced in listOf(false, true)) {
        scenario(enhanced) {
            settings.setGlobal(Binding.HOTKEY_QUICKSAVE, Input(shortcut = listOf(773, 700), virtual = true))
            settings.setGlobal(Binding.HOTKEY_QUICKLOAD, Input(shortcut = listOf(773, 701), virtual = true))
            beginTouch()
            check(!handleTouchButton(773, true, 0))
            // A single pointer hitting both overlapping buttons cannot save or load.
            check(!handleTouchButton(700, true, 0))
            check(!handleTouchButton(701, true, 0))
            expect()
            check(!handleTouchButton(700, false, null))
            check(!handleTouchButton(701, false, null))
            handleKeyPress(KeyEvent(700))
            handleKeyRelease(KeyEvent(700))
            check(!handleTouchButton(700, true, null)) // Sliding onto A.
            check(!handleTouchButton(700, false, null))
            expect()
            check(handleTouchButton(700, true, 1))
            check(handleTouchButton(700, true, 1))
            check(handleTouchButton(700, false, null))
            expect(9900)
            check(handleTouchButton(701, true, 2))
            check(handleTouchButton(701, false, null))
            check(!handleTouchButton(773, false, null))
            expect(9901)
            beginTouch()
            check(!handleTouchButton(701, true, 2))
            check(handleTouchButton(773, true, 0))
            expect(9901)
            reset()
            check(!handleTouchButton(701, true, 2))
            beginTouch() // Previous gesture was cancelled without a release.
            check(!handleTouchButton(773, true, 0))
            running = false
            handleTouchButton(700, true, 1)
            expect()
        }
        scenario(enhanced) {
            settings.setGlobal(Binding.HOTKEY_QUICKSAVE, Input(shortcut = listOf(709, 700), virtual = true))
            settings.setGlobal(Binding.HOTKEY_QUICKLOAD, Input(shortcut = listOf(709, 700)))
            beginTouch()
            handleTouchButton(709, true, 3)
            handleKeyPress(KeyEvent(700))
            expect()
            handleTouchButton(700, true, 1)
            handleKeyPress(KeyEvent(709))
            expect(9900, 9901)
            settings.setGlobal(Binding.HOTKEY_QUICKLOAD, Input(shortcut = listOf(700, 709, 705), virtual = true))
            beginTouch()
            for (button in listOf(700, 709, 705)) {
                check(!handleTouchButton(button, true, button))
            }
            expect()
        }
        scenario(enhanced) {
            settings.setGlobal(Binding.HOTKEY_QUICKLOAD, Input(shortcut = listOf(96, 97)))
            settings.setOverride(Binding.HOTKEY_QUICKSAVE, Input(key = 96))
            handleKeyPress(KeyEvent(96))
            handleKeyPress(KeyEvent(97))
            handleKeyRelease(KeyEvent(97))
            handleKeyRelease(KeyEvent(96))
            expect(700, -700)
            settings.setOverride(Binding.HOTKEY_QUICKSAVE, null)
        }
        scenario(enhanced) {
            val device = android.view.Device(motionRanges = listOf(android.view.Range(0), android.view.Range(1)))
            settings.setGlobal(Binding.HOTKEY_QUICKSAVE, Input(shortcut = listOf(-1, -3)))
            handleMotionEvent(MotionEvent(1, 0f, device = device, y = 1f))
            handleMotionEvent(MotionEvent(1, 1f, device = device, y = 0f))
            expect()
            handleMotionEvent(MotionEvent(1, 1f, device = device, y = 1f))
            expect(9900)
        }
        scenario(enhanced) {
            settings.setGlobal(Binding.HOTKEY_QUICKSAVE, Input(shortcut = listOf(-31)))
            handleMotionEvent(MotionEvent(1, 1f))
            expect(9900)
            reset()
            handleMotionEvent(MotionEvent(1, 1f))
            expect()
            handleMotionEvent(MotionEvent(1, 0f))
            handleMotionEvent(MotionEvent(1, 1f))
            expect(9900)
        }
        scenario(enhanced) {
            settings.setGlobal(Binding.HOTKEY_ENABLE, Input(key = 103))
            settings.setGlobal(Binding.HOTKEY_QUICKSAVE, Input(shortcut = listOf(96)))
            handleKeyPress(KeyEvent(96))
            handleKeyPress(KeyEvent(96, repeatCount = 1))
            handleKeyPress(KeyEvent(96))
            handleKeyRelease(KeyEvent(96))
            expect(9900)
            settings.setGlobal(Binding.HOTKEY_QUICKSAVE, Input())
            handleKeyPress(KeyEvent(96))
            handleKeyRelease(KeyEvent(96))
            expect(700, -700)
        }
        scenario(enhanced) {
            settings.setGlobal(Binding.HOTKEY_QUICKSAVE, Input(shortcut = listOf(102, 96)))
            settings.setGlobal(Binding.HOTKEY_QUICKLOAD, Input(shortcut = listOf(102, 97)))
            handleKeyPress(KeyEvent(102, 1))
            handleKeyPress(KeyEvent(96, 2))
            handleKeyRelease(KeyEvent(96, 2))
            expect(700, -700)
            handleKeyPress(KeyEvent(96, 1))
            handleKeyRelease(KeyEvent(96, 1))
            handleKeyPress(KeyEvent(97, 1))
            handleKeyRelease(KeyEvent(97, 1))
            handleKeyRelease(KeyEvent(102, 1))
            expect(9900, 9901)
            handleKeyPress(KeyEvent(97))
            handleKeyPress(KeyEvent(102))
            expect(9901)
            onDeviceRemoved(1)
            handleKeyPress(KeyEvent(97))
            reset()
            handleKeyPress(KeyEvent(102))
            expect()
        }
        scenario(enhanced) {
            settings.setGlobal(Binding.HOTKEY_QUICKLOAD, Input(shortcut = listOf(102, -31)))
            handleKeyPress(KeyEvent(102))
            for (value in listOf(0.8f, 0.45f, 0.9f, 0f)) handleMotionEvent(MotionEvent(1, value))
            expect(9901)
            handleKeyRelease(KeyEvent(102))
            settings.setGlobal(Binding.HOTKEY_QUICKSAVE, Input(shortcut = listOf(104)))
            handleKeyPress(KeyEvent(104))
            handleKeyRelease(KeyEvent(104))
            expect(9900)
        }
        scenario(enhanced) {
            settings.setGlobal(Binding.HOTKEY_QUICKSAVE, Input(shortcut = listOf(102, 97, 98)))
            handleKeyPress(KeyEvent(102))
            handleKeyPress(KeyEvent(97))
            reset()
            handleKeyPress(KeyEvent(98))
            expect()
            handleKeyPress(KeyEvent(97))
            handleKeyPress(KeyEvent(102))
            expect(9900)
        }
        scenario(enhanced) {
            settings.setGlobal(Binding.HOTKEY_ENABLE, Input(key = 102))
            settings.setGlobal(Binding.HOTKEY_QUICKSAVE, axis)
            handleMotionEvent(MotionEvent(1, 1f))
            handleKeyPress(KeyEvent(102))
            handleMotionEvent(MotionEvent(1, 1f))
            expect()
            handleMotionEvent(MotionEvent(1, 0f))
            handleMotionEvent(MotionEvent(1, 1f))
            expect(9900)
            handleMotionEvent(MotionEvent(1, 0f))
            handleKeyRelease(KeyEvent(102))
        }
        scenario(enhanced) {
            settings.setGlobal(Binding.HOTKEY_ENABLE, Input(key = 102))
            settings.setGlobal(Binding.HOTKEY_QUICKSAVE, Input(key = 96))
            handleKeyPress(KeyEvent(102, 1))
            handleKeyPress(KeyEvent(96, 2))
            expect(700)
            handleKeyPress(KeyEvent(96, 1))
            handleKeyPress(KeyEvent(96, 1, repeatCount = 1))
            expect(9900)
            onDeviceRemoved(1)
            check(!hotkeyIsPressed)
            handleKeyRelease(KeyEvent(96, 2))
            expect(-700)
        }
        scenario(enhanced) {
            settings.setGlobal(Binding.HOTKEY_ENABLE, Input(key = 102))
            settings.setGlobal(Binding.HOTKEY_SWAP, Input(key = 99))
            settings.setGlobal(Binding.CIRCLEPAD_RIGHT, Input(key = 99))
            handleKeyPress(KeyEvent(102, 1))
            handleKeyPress(KeyEvent(99, 1))
            check(hotkeyIsPressed)
            expect()
            handleKeyPress(KeyEvent(99, 2))
            handleKeyRelease(KeyEvent(102, 1))
            handleKeyRelease(KeyEvent(99, 1))
            check(!hotkeyIsPressed)
            expect(713)
            handleKeyRelease(KeyEvent(99, 2))
            expect(-713)
        }
        scenario(enhanced) {
            settings.setGlobal(Binding.HOTKEY_ENABLE, Input(key = 102))
            settings.setGlobal(Binding.HOTKEY_SWAP, axis)
            settings.setGlobal(Binding.CIRCLEPAD_RIGHT, axis)
            handleKeyPress(KeyEvent(102))
            handleMotionEvent(MotionEvent(1, 0.3f))
            handleMotionEvent(MotionEvent(1, 1f))
            check(hotkeyIsPressed)
            handleKeyRelease(KeyEvent(102))
            handleMotionEvent(MotionEvent(1, 0.3f))
            check(!hotkeyIsPressed)
            handleMotionEvent(MotionEvent(1, 0f))
            expect()
            handleMotionEvent(MotionEvent(1, 0.3f))
            handleKeyPress(KeyEvent(102))
            handleMotionEvent(MotionEvent(1, 1f))
            check(!hotkeyIsPressed)
            handleMotionEvent(MotionEvent(1, 0f))
            handleKeyRelease(KeyEvent(102))
            expect(713, 713, -713)
        }
        scenario(enhanced) {
            settings.setGlobal(Binding.HOTKEY_ENABLE, Input(key = 102))
            settings.setGlobal(Binding.HOTKEY_QUICKSAVE, axis)
            settings.setGlobal(Binding.BUTTON_A, axis)
            handleKeyPress(KeyEvent(102, 1))
            handleMotionEvent(MotionEvent(1, 1f))
            handleMotionEvent(MotionEvent(2, 1f))
            expect(9900, 700)
            onDeviceRemoved(2)
            expect(-700)
            check(hotkeyIsPressed)
            onDeviceRemoved(1)
            check(!hotkeyIsPressed)
        }
        scenario(enhanced) {
            handleKeyPress(KeyEvent(96))
            reset() // Drawer takes the release event.
            handleKeyPress(KeyEvent(96, repeatCount = 1))
            expect(700, -700)
            handleKeyPress(KeyEvent(96))
            handleKeyRelease(KeyEvent(96))
            expect(700, -700)
        }
        scenario(enhanced) {
            settings.setGlobal(Binding.HOTKEY_ENABLE, Input(key = 102))
            settings.setGlobal(Binding.HOTKEY_SWAP, Input(key = 96))
            handleKeyPress(KeyEvent(96))
            handleKeyPress(KeyEvent(102))
            handleKeyRelease(KeyEvent(96))
            handleKeyRelease(KeyEvent(102))
            expect(700, -700)
            handleKeyPress(KeyEvent(102))
            handleKeyPress(KeyEvent(96))
            check(hotkeyIsPressed)
            handleKeyRelease(KeyEvent(102))
            handleKeyRelease(KeyEvent(96))
            check(!hotkeyIsPressed)
            expect()
        }
        scenario(enhanced) {
            settings.setGlobal(Binding.BUTTON_A, axis)
            settings.setGlobal(Binding.HOTKEY_SWAP, Input(key = 107))
            handleMotionEvent(MotionEvent(1, 1f))
            handleKeyPress(KeyEvent(107))
            reset()
            expect(700, -700)
        }
        scenario(enhanced) {
            handleKeyPress(KeyEvent(96, 1))
            onDeviceRemoved(2)
            expect(700)
            handleKeyPress(KeyEvent(96, 2))
            onDeviceRemoved(1)
            expect()
            handleKeyRelease(KeyEvent(96, 2))
            expect(-700)
        }
        scenario(enhanced) {
            settings.setGlobal(Binding.BUTTON_A, axis)
            handleMotionEvent(MotionEvent(1, 1f))
            handleMotionEvent(MotionEvent(2, 0f))
            handleMotionEvent(MotionEvent(1, 0f))
            expect(700, -700)
        }
        scenario(enhanced) {
            settings.setGlobal(Binding.CIRCLEPAD_RIGHT, Input(key = 99))
            handleKeyPress(KeyEvent(99, 1))
            handleKeyPress(KeyEvent(99, 2))
            onDeviceRemoved(1)
            check(NativeLibrary.lastX == 1f)
            expect(713)
            handleKeyRelease(KeyEvent(99, 2))
            expect(-713)
            handleKeyPress(KeyEvent(99, 1))
            reset()
            expect(713, -713)
        }
        scenario(enhanced) {
            settings.setGlobal(Binding.CSTICK_RIGHT, axis)
            handleMotionEvent(MotionEvent(1, 1f))
            handleKeyPress(KeyEvent(96, 2))
            handleMotionEvent(MotionEvent(1, 0f, MotionEvent.ACTION_CANCEL))
            expect(718, 700, -718)
            handleKeyRelease(KeyEvent(96, 2))
            expect(-700)
        }
        for ((binding, stick) in listOf(Binding.CIRCLEPAD_RIGHT to 713, Binding.CSTICK_RIGHT to 718)) {
            scenario(enhanced) {
                settings.setGlobal(binding, axis)
                handleMotionEvent(MotionEvent(1, 1f))
                onDeviceRemoved(2)
                expect(stick)
                handleMotionEvent(MotionEvent(2, 0.4f))
                check(NativeLibrary.lastX == 1f)
                onDeviceRemoved(1)
                check(NativeLibrary.lastX == 0.4f)
                onDeviceRemoved(2)
                expect(stick, stick, -stick)
                handleMotionEvent(MotionEvent(1, 1f))
                reset()
                expect(stick, -stick)
            }
        }
        scenario(enhanced) {
            settings.setGlobal(Binding.CIRCLEPAD_RIGHT, axis)
            handleMotionEvent(MotionEvent(1, 1f))
            handleKeyPress(KeyEvent(96))
            expect(713, 700)
            running = false
            reset()
            expect()
        }
        scenario(enhanced) {
            settings.setGlobal(Binding.CIRCLEPAD_RIGHT, axis)
            settings.setGlobal(BooleanSetting.SWAP_LEFT_STICK_DPAD, true)
            handleMotionEvent(MotionEvent(1, 1f))
            check(events.last() == 712)
            events.clear()
            onDeviceRemoved(1)
            expect(-712)
            settings.setGlobal(BooleanSetting.SWAP_LEFT_STICK_DPAD, false)
            // The swapped D-pad sends a neutral stick on full reset.
            reset()
            expect(-713)
            running = false
        }
    }
    scenario(true) {
        handleKeyPress(KeyEvent(105, 1))
        handleKeyRelease(KeyEvent(105, 1))
        handleKeyPress(KeyEvent(104, 2))
        expect(700, 701)
        onDeviceRemoved(3)
        expect()
        onDeviceRemoved(1)
        expect(-700)
        onDeviceRemoved(2)
        expect(-701)
    }
    println("PASS $count event-handler cases: hotkeys, drawer, axes, device removal and stale session")
}
