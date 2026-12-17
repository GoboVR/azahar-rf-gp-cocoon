// Licensed under GPLv3 or any later version. See LICENSE.txt.
package org.citra.citra_emu.features.settings.ui

import android.content.Context
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import androidx.appcompat.app.AlertDialog
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import org.citra.citra_emu.R
import org.citra.citra_emu.features.input.GamepadHelper
import org.citra.citra_emu.features.input.Input
import org.citra.citra_emu.features.input.PadRules
import org.citra.citra_emu.features.input.QuickStateKeys
import org.citra.citra_emu.features.settings.model.InputMappingSetting
import org.citra.citra_emu.features.settings.model.StringSetting
import org.citra.citra_emu.features.settings.model.view.InputBindingSetting

/** Capture one overlapping press on one device, then review it with normal dialog controls. */
internal class QuickStateDialog(
    private val context: Context,
    private val item: InputBindingSetting,
    private val changed: () -> Unit
) {
    private val target = item.inputSetting
    private fun save(input: Input) {
        item.settings.setBySettingsContext(target, input)
        changed()
    }

    fun show() {
        val prompt = object : AlertDialog(context) {
            private var owner: Int? = null
            private val held = mutableSetOf<Int>()
            private var chord = emptyList<Int>()
            private var releasing = false
            private var invalid = false

            private fun update(device: Int, code: Int, down: Boolean) {
                if (!isShowing || (owner != null && owner != device)) return
                if (down) {
                    if (!held.add(code)) return
                    owner = device
                    val current = held.map(PadRules::canonical).distinct()
                    if (current.size > QuickStateKeys.MAX_KEYS || (releasing && !chord.containsAll(current))) {
                        invalid = true
                    }
                    if (!releasing) chord = current
                    setMessage(if (invalid) context.getString(R.string.gp_quick_retry)
                        else target.displayValue(Input(shortcut = chord)))
                } else if (held.remove(code)) {
                    releasing = true
                    if (held.isEmpty()) {
                        dismiss()
                        if (invalid) this@QuickStateDialog.show() else review(chord)
                    }
                }
            }

            override fun dispatchKeyEvent(event: KeyEvent): Boolean {
                val code = event.keyCode.takeIf { it != KeyEvent.KEYCODE_UNKNOWN } ?: event.scanCode
                if (!QuickStateKeys.allowed(code)) return super.dispatchKeyEvent(event)
                when {
                    event.isCanceled -> cancel()
                    event.action == KeyEvent.ACTION_UP -> update(event.deviceId, code, false)
                    event.action == KeyEvent.ACTION_DOWN && event.repeatCount == 0 ->
                        update(event.deviceId, code, true)
                }
                return true
            }

            override fun dispatchGenericMotionEvent(event: MotionEvent): Boolean {
                val pad = event.device
                if (pad == null || !event.isFromSource(InputDevice.SOURCE_CLASS_JOYSTICK) ||
                    event.actionMasked != MotionEvent.ACTION_MOVE
                ) return super.dispatchGenericMotionEvent(event)
                for (range in pad.motionRanges) {
                    val axis = range.axis
                    if (axis !in 0..63 || range.source and InputDevice.SOURCE_CLASS_JOYSTICK == 0) continue
                    val value = GamepadHelper.scaleAxis(pad, axis, event.getAxisValue(axis))
                    for (dir in intArrayOf(1, -1)) {
                        val code = PadRules.axis(axis, dir)
                        if (value * dir > 0.55f) update(event.deviceId, code, true)
                        else if (value * dir < 0.35f) update(event.deviceId, code, false)
                    }
                }
                return true
            }
        }
        prompt.setTitle(item.nameId)
        prompt.setMessage(context.getString(R.string.gp_quick_capture, QuickStateKeys.MAX_KEYS))
        prompt.setButton(AlertDialog.BUTTON_NEGATIVE, context.getString(android.R.string.cancel)) { _, _ -> }
        if (item.settings.get(target)?.empty == false) {
            prompt.setButton(AlertDialog.BUTTON_NEUTRAL, context.getString(R.string.clear)) { _, _ ->
                save(Input())
            }
        }
        prompt.show()
    }

    private fun label(setting: InputMappingSetting): String = with(GamepadHelper) {
        fun title(keys: List<InputMappingSetting>, titles: List<Int>) =
            context.getString(titles[keys.indexOf(setting)])
        when (setting) {
            in hotKeys -> title(hotKeys, hotkeyTitles)
            in buttonKeys -> title(buttonKeys, buttonTitles)
            in triggerKeys -> title(triggerKeys, triggerTitles)
            in dPadButtonKeys -> context.getString(R.string.controller_dpad) + " " + title(dPadButtonKeys, dPadTitles)
            in circlePadKeys -> context.getString(R.string.controller_circlepad) + " " + title(circlePadKeys, axisTitles)
            in cStickKeys -> context.getString(R.string.controller_c) + " " + title(cStickKeys, axisTitles)
            else -> setting.name
        }
    }

    private fun review(keys: List<Int>) {
        val proposed = Input(shortcut = keys)
        val name = target.displayValue(proposed)
        val used = mutableListOf<String>()
        val rules = runCatching { PadRules.decode(item.settings.get(StringSetting.GP_PAD)) }
            .getOrDefault(emptyList())
        for (setting in InputMappingSetting.entries) {
            if (setting == target) continue
            val other = item.settings.get(setting)?.physicalKeys().orEmpty()
            val common = keys.filter { it in other }
            if (common.isEmpty()) continue
            if (setting.isQuickState && QuickStateKeys.ambiguous(keys, other)) {
                MaterialAlertDialogBuilder(context)
                    .setTitle(R.string.gp_quick_conflict)
                    .setMessage(context.getString(R.string.gp_quick_overlap, name, label(setting)))
                    .setNegativeButton(android.R.string.cancel, null)
                    .setPositiveButton(R.string.gp_quick_again) { _, _ -> show() }.show()
                return
            }
            used += target.displayValue(Input(shortcut = common)) + " → " + label(setting)
        }
        for (rule in rules) {
            if (rule.source in keys) {
                used += target.displayValue(Input(shortcut = listOf(rule.source))) + " → " +
                    context.getString(R.string.gp_pad_title) + " (" +
                    rule.targets.joinToString(" + ") { PadRules.buttons.getValue(it) } + ")"
            }
        }
        val message = buildString {
            append(context.getString(item.nameId)).append("  ·  ").append(name)
            if (used.isNotEmpty()) {
                append("\n\n").append(used.joinToString("\n")).append("\n\n")
                append(context.getString(R.string.gp_quick_warning))
            }
        }
        MaterialAlertDialogBuilder(context)
            .setTitle(if (used.isEmpty()) R.string.gp_quick_confirm else R.string.gp_quick_conflict)
            .setMessage(message)
            .setNegativeButton(android.R.string.cancel, null)
            .setNeutralButton(R.string.gp_quick_again) { _, _ -> show() }
            .setPositiveButton(if (used.isEmpty()) android.R.string.ok else R.string.gp_quick_accept) { _, _ ->
                save(proposed)
            }.show()
    }
}
