// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

package org.citra.citra_emu.features.input

import android.content.Context
import android.os.Handler
import android.os.Looper
import android.view.KeyEvent
import android.view.MotionEvent
import android.widget.Toast
import kotlin.math.abs
import org.citra.citra_emu.NativeLibrary
import org.citra.citra_emu.R
import org.citra.citra_emu.display.ScreenAdjustmentUtil
import org.citra.citra_emu.features.settings.model.BooleanSetting
import org.citra.citra_emu.features.settings.model.CitraSettings
import org.citra.citra_emu.features.settings.model.IntListSetting
import org.citra.citra_emu.features.settings.model.StringSetting
import org.citra.citra_emu.features.settings.utils.SettingsFile
import org.citra.citra_emu.utils.EmulationLifecycleUtil
import org.citra.citra_emu.utils.Log
import org.citra.citra_emu.utils.TurboHelper

class GamepadEventHandler(
    private val screenAdjustmentUtil: ScreenAdjustmentUtil,
    private val context: Context,
    private val sessionActive: () -> Boolean
) {

    private val hotkeyButtons = Hotkey.entries.map { it.button }.toSet()
    private data class Physical(val device: Int, val code: Int)
    private val activeHotkeys = mutableMapOf<Physical, List<Int>>()
    // A shared analog direction chooses its destination on deflection, before
    // crossing the digital threshold. Keep it until the stick returns to neutral.
    private val axisRoutes = mutableMapOf<Physical, Boolean>()
    val hotkeyIsPressed: Boolean
        get() = activeHotkeys.values.any { keys -> keys.any { it != Hotkey.ENABLE.button } }

    private val quick = QuickStateKeys { if (sessionActive()) handleHotkey(it) }
    private val heldInputs = HeldInputs()
    private val heldKeyAxes = mutableMapOf<Int, List<Pair<Int, Int>>>()
    private val analogByDevice = mutableMapOf<Int, Map<Int, Pair<Float, Float>>>()
    private val stickDpadSwap = StickDpadSwap()
    private val main = Handler(Looper.getMainLooper())
    private var profile = PadRules.EMPTY
    private var router = createRouter(emptyList())

    // Ordinary buttons, combos and enhanced bindings share one output reference count.
    private fun createRouter(rules: List<PadRules.Rule>) = PadRouter(
        rules,
        { button, down ->
            val state = if (down) NativeLibrary.ButtonState.PRESSED else NativeLibrary.ButtonState.RELEASED
            stickDpadSwap.onButton("", button, state)
        },
        { task, delay -> main.postDelayed(task, delay) },
        { task -> main.removeCallbacks(task) },
        sessionActive
    )

    private fun refreshProfile() {
        val current = CitraSettings.activeSettings.get(StringSetting.GP_PAD)
        if (profile != current) {
            reset()
            profile = current
            router = createRouter(runCatching { PadRules.decode(current) }.getOrDefault(emptyList()))
        }
        val conflict = quick.configure(
            InputMappingManager.getMappingForButton(Hotkey.QUICKSAVE.button),
            InputMappingManager.getMappingForButton(Hotkey.QUICKLOAD.button)
        )
        if (conflict) Toast.makeText(context, R.string.gp_quick_disabled, Toast.LENGTH_SHORT).show()
    }

    fun beginTouch() {
        quick.resetTouch()
        refreshProfile()
    }

    fun handleTouchButton(button: Int, down: Boolean, pointerId: Int?): Boolean =
        quick.input(null, button, down, pointerId)

    fun onDeviceRemoved(deviceId: Int) {
        if (!sessionActive()) {
            reset()
            return
        }
        quick.removeDevice(deviceId)
        router.removeDevice(deviceId)
        axisRoutes.keys.removeAll { it.device == deviceId }
        activeHotkeys.keys.filter { it.device == deviceId }.forEach { releaseHotkeys(it) }
        heldInputs.removeDevice(deviceId) { code, owner -> releaseBinding(code, owner) }
        analogByDevice.remove(deviceId)?.keys?.forEach { publishStick(it) }
    }

    private fun combo(down: Boolean) {
        val buttons = CitraSettings.activeSettings.get(IntListSetting.COMBO_BUTTON_BUTTONS)
        router.normal(-1, Int.MAX_VALUE, buttons.filter { it >= 0 }, down)
    }

    fun handleKeyPress(event: KeyEvent): Boolean {
        val key = if (event.keyCode == 0) event.scanCode else event.keyCode
        refreshProfile()
        updateStickDpadSwap(event.device?.descriptor ?: "")
        if (event.repeatCount == 0 && quick.input(event.deviceId, key, true)) return true
        if (router.maps(key)) {
            if (event.repeatCount == 0) router.input(event.deviceId, key, true)
            return true
        }
        val axes = InputMappingManager.getOutAxesForKey(key)
        val buttons = InputMappingManager.getOutButtonsForKey(key)
        if (buttons.isEmpty() && axes.isEmpty()) return false
        // A repeat after focus loss must not recreate a cleared press or retrigger a hotkey.
        if (event.repeatCount != 0) return true
        return pressBinding(buttons, Physical(event.deviceId, key), axes)
    }

    private fun hotkeysEnabled(device: Int): Boolean =
        InputMappingManager.getMappingForButton(Hotkey.ENABLE.button)?.empty != false ||
            activeHotkeys.any { (source, keys) ->
                source.device == device && Hotkey.ENABLE.button in keys
            }

    // Only ordinary game input is shared between controllers. A modifier or
    // shortcut on one controller must never change the other controller's route.
    private fun pressBinding(
        buttons: List<Int>,
        source: Physical,
        axes: List<Pair<Int, Int>> = emptyList(),
        axisHotkey: Boolean? = null
    ): Boolean {
        val (device, code) = source
        if (source in activeHotkeys || heldInputs.contains(code, device)) return true
        val enable = Hotkey.ENABLE.button
        val modifier = enable in buttons
        val hotkeys = if (modifier || (axisHotkey ?: hotkeysEnabled(device))) {
            buttons.filter { it in hotkeyButtons && !(quick.conflict &&
                (it == Hotkey.QUICKSAVE.button || it == Hotkey.QUICKLOAD.button)) }
        } else emptyList()
        val passThrough = modifier || hotkeys.isEmpty()
        val ordinary = if (passThrough) buttons.filterNot { it in hotkeyButtons } else emptyList()
        val hasGameInput = ordinary.isNotEmpty() || (passThrough && axes.isNotEmpty())
        if (hasGameInput && heldInputs.press(code, device)) {
            if (axes.isNotEmpty()) {
                heldKeyAxes[code] = axes.toList()
                publishKeyAxes(axes)
            }
            if (ordinary.isNotEmpty()) router.normal(device, code, ordinary, true)
        }
        if (hotkeys.isNotEmpty()) {
            val first = hotkeys.filter { key ->
                key != enable && activeHotkeys.values.none { key in it }
            }
            activeHotkeys[source] = hotkeys
            first.forEach { handleHotkey(it) }
        } else if (!hasGameInput) {
            // An unmodified hotkey-only axis still counts as a press. A later
            // modifier must not trigger a save on the next motion sample.
            activeHotkeys[source] = emptyList()
        }
        return hasGameInput || hotkeys.isNotEmpty()
    }

    fun handleKeyRelease(event: KeyEvent): Boolean {
        val key = if (event.keyCode == 0) event.scanCode else event.keyCode
        refreshProfile()
        updateStickDpadSwap(event.device?.descriptor ?: "")
        if (quick.input(event.deviceId, key, false)) return true
        if (router.maps(key)) {
            router.input(event.deviceId, key, false)
            return true
        }
        val shortcut = releaseHotkeys(Physical(event.deviceId, key))
        val owner = heldInputs.release(key, event.deviceId)
        if (owner != null) {
            releaseBinding(key, owner)
            return true
        }
        return shortcut || InputMappingManager.getOutButtonsForKey(key).isNotEmpty() ||
            InputMappingManager.getOutAxesForKey(key).isNotEmpty()
    }

    private fun releaseBinding(code: Int, owner: Int) {
        router.normal(owner, code, emptyList(), false)
        heldKeyAxes.remove(code)?.let { publishKeyAxes(it) }
    }

    private fun releaseHotkeys(source: Physical): Boolean {
        val keys = activeHotkeys.remove(source) ?: return false
        for (button in keys) {
            if (activeHotkeys.values.any { button in it }) continue
            if (button == Hotkey.COMBO_BUTTON.button) combo(false)
            handleHotkeyRelease(button)
        }
        return true
    }

    private fun handleHotkeyRelease(button: Int) {
        Log.debug("Handling hotkey button release: " + button)
        if (button == Hotkey.TURBO_HOLD.button) {
            TurboHelper.setTurboEnabled(false, false)
        }
    }

    private fun handleHotkey(button: Int) {
        Log.debug("Handling hotkey button press: " + button)
        when (button) {
            Hotkey.SWAP_SCREEN.button -> screenAdjustmentUtil.swapScreen()

            Hotkey.CYCLE_LAYOUT.button -> screenAdjustmentUtil.cycleLayouts()

            Hotkey.CLOSE_GAME.button -> EmulationLifecycleUtil.closeGame()

            Hotkey.PAUSE_OR_RESUME.button -> EmulationLifecycleUtil.pauseOrResume()

            Hotkey.TURBO_TOGGLE.button -> TurboHelper.toggleTurbo(true)

            Hotkey.TURBO_HOLD.button -> TurboHelper.setTurboEnabled(true, false)

            Hotkey.QUICKSAVE.button -> {
                val accepted = NativeLibrary.saveState(NativeLibrary.QUICKSAVE_SLOT, 0L)
                val message = if (accepted) R.string.saving else R.string.state_busy
                Toast.makeText(context, message, Toast.LENGTH_SHORT).show()
            }

            Hotkey.QUICKLOAD.button -> {
                NativeLibrary.requestQuickLoad()
            }

            Hotkey.COMBO_BUTTON.button -> {
                combo(true)
            }

            Hotkey.SWAP_LEFT_STICK_DPAD.button -> toggleStickDpadSwap()

            else -> {}
        }
    }

    private fun toggleStickDpadSwap() {
        val setting = BooleanSetting.SWAP_LEFT_STICK_DPAD
        val swapped = !CitraSettings.activeSettings.get(setting)
        CitraSettings.activeSettings.setByCurrentState(setting, swapped)
        updateStickDpadSwap("")
        SettingsFile.saveSetting(setting, CitraSettings.activeSettings)
        val message = if (swapped) {
            R.string.left_stick_dpad_swapped_toast
        } else {
            R.string.left_stick_dpad_normal_toast
        }
        Toast.makeText(context, context.getString(message), Toast.LENGTH_SHORT).show()
    }

    /** Takes over what the setting is now, which can also be changed in the settings */
    private fun updateStickDpadSwap(descriptor: String) {
        stickDpadSwap.setSwapped(
            descriptor,
            CitraSettings.activeSettings.get(BooleanSetting.SWAP_LEFT_STICK_DPAD)
        )
    }

    private fun routeAxis(
        axisPair: Pair<Int, Int>,
        code: Int,
        magnitude: Float,
        device: Int,
        hasStick: Boolean
    ): Boolean {
        val buttons = InputMappingManager.getOutButtonsForAxis(axisPair)
        if (buttons.isEmpty()) return true
        val source = Physical(device, code)
        val shared = hasStick && Hotkey.ENABLE.button !in buttons && buttons.any { it in hotkeyButtons }
        val shortcut = when {
            magnitude == 0f -> {
                axisRoutes.remove(source)
                null
            }
            shared -> axisRoutes.getOrPut(source) { hotkeysEnabled(device) }
            else -> null
        }
        val threshold = InputMappingManager.getMappingForButton(buttons[0])?.threshold ?: 0.5f
        if (magnitude > threshold) {
            pressBinding(buttons, source, axisHotkey = shortcut)
        } else {
            releaseHotkeys(source)
            heldInputs.release(code, device)?.let { releaseBinding(code, it) }
        }
        return shortcut != true
    }

    private fun publishKeyAxes(axes: List<Pair<Int, Int>>) {
        axes.mapNotNull { GamepadHelper.getJoystickComponent(it.first)?.joystickType }
            .distinct().forEach { publishStick(it) }
    }

    // Keep a second controller's neutral samples from cancelling a held stick.
    // Prefer one complete vector to mixing X and Y from different controllers.
    private fun publishStick(stick: Int) {
        var x = 0f
        var y = 0f
        for (values in analogByDevice.values) {
            val (dx, dy) = values[stick] ?: continue
            if (dx * dx + dy * dy > x * x + y * y) {
                x = dx
                y = dy
            }
        }
        for (axes in heldKeyAxes.values) {
            for ((axis, direction) in axes) {
                val component = GamepadHelper.getJoystickComponent(axis) ?: continue
                if (component.joystickType != stick) continue
                if (component.isVertical) y += direction else x += direction
            }
        }
        stickDpadSwap.onStick("", stick, x, y)
    }

    fun handleMotionEvent(event: MotionEvent): Boolean {
        if (event.actionMasked == MotionEvent.ACTION_CANCEL) {
            onDeviceRemoved(event.deviceId)
            return true
        }
        val device = event.device ?: return false
        refreshProfile()
        val descriptor = device.descriptor
        updateStickDpadSwap(descriptor)
        val stickAccumulator = HashMap<Int, Pair<Float, Float>>()

        quick.releaseAxes(event)
        for (range in device.motionRanges) {
            val axis = range.axis
            val origValue = event.getAxisValue(axis)
            val value = GamepadHelper.scaleAxis(device, axis, origValue)
            val activeDirection = when {
                value > 0.1f -> 1
                value < -0.1f -> -1
                else -> 0
            }

            for (dir in intArrayOf(1, -1)) {
                // treat this movement as TWO movements: one that is the actual movement and
                // one that is a movement to position 0 in the opposite direction. This ensures
                // axis->button combos get correctly released.
                val axisPair = Pair(axis, dir)
                val magnitude = if (dir == activeDirection) abs(value) else 0f

                val code = PadRules.axis(axis, dir)
                if (quick.axis(event.deviceId, code, magnitude)) continue
                if (router.maps(code)) {
                    if (magnitude > 0.5f || magnitude < 0.35f) {
                        router.input(event.deviceId, code, magnitude > 0.5f)
                    }
                    continue
                }

                val axes = InputMappingManager.getOutAxesForAxis(axisPair)
                if (!routeAxis(axisPair, code, magnitude, event.deviceId, axes.isNotEmpty())) continue
                axes.forEach { (outAxis, outDir) ->
                    val component = GamepadHelper.getJoystickComponent(outAxis) ?: return@forEach
                    val current =
                        stickAccumulator.getOrDefault(component.joystickType, Pair(0f, 0f))
                    val contribution = magnitude * outDir
                    stickAccumulator[component.joystickType] = if (component.isVertical) {
                        Pair(current.first, contribution + current.second)
                    } else {
                        Pair(contribution + current.first, current.second)
                    }
                }
            }
        }
        val previous = analogByDevice[event.deviceId]
        if (stickAccumulator.isNotEmpty() || previous != null) {
            stickAccumulator.values.removeAll { it.first == 0f && it.second == 0f }
            if (stickAccumulator.isEmpty()) analogByDevice.remove(event.deviceId)
            else analogByDevice[event.deviceId] = stickAccumulator
            previous?.keys?.forEach { if (it !in stickAccumulator) publishStick(it) }
            stickAccumulator.keys.forEach { publishStick(it) }
        }
        return true
    }

    fun reset() {
        // Discard stale activity state without delivering releases to a replacement game.
        val release = sessionActive()
        quick.reset()
        router.reset(release)
        if (release) {
            activeHotkeys.values.flatten().distinct().forEach { handleHotkeyRelease(it) }
            val sticks = mutableSetOf<Int>()
            analogByDevice.values.forEach { sticks.addAll(it.keys) }
            heldKeyAxes.values.forEach { axes ->
                axes.mapNotNullTo(sticks) { GamepadHelper.getJoystickComponent(it.first)?.joystickType }
            }
            sticks.forEach { stickDpadSwap.onStick("", it, 0f, 0f) }
        }
        activeHotkeys.clear()
        axisRoutes.clear()
        heldInputs.clear()
        heldKeyAxes.clear()
        analogByDevice.clear()
        stickDpadSwap.reset(release)
    }
}
