// Licensed under GPLv3 or any later version. See LICENSE.txt.
package org.citra.citra_emu.features.settings.ui

import org.citra.citra_emu.contracts.locatedIn
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.widget.Toast
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AlertDialog
import androidx.lifecycle.lifecycleScope
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import kotlin.math.abs
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.citra.citra_emu.R
import org.citra.citra_emu.features.input.GamepadHelper
import org.citra.citra_emu.features.input.PadProfile
import org.citra.citra_emu.features.input.PadRules
import org.citra.citra_emu.features.input.PadRules.Mode
import org.citra.citra_emu.features.input.PadRules.Rule
import org.citra.citra_emu.features.settings.model.CitraSettings
import org.citra.citra_emu.features.settings.model.StringSetting

internal class PadEditor(
    private val host: SettingsFragment,
    private val settings: () -> CitraSettings
) {
    private val key = StringSetting.GP_PAD
    private val context get() = host.requireContext()
    private val modes get() = context.resources.getStringArray(R.array.gp_pad_modes)
    private fun dialog() = MaterialAlertDialogBuilder(context)
    private fun message(id: Int) = Toast.makeText(context, id, Toast.LENGTH_LONG).show()

    private val export = host.registerForActivityResult(
        ActivityResultContracts.CreateDocument("text/plain").locatedIn("pad")
    ) { uri ->
        if (uri == null) return@registerForActivityResult
        val resolver = context.contentResolver
        val snapshot = PadProfile.from(settings())
        host.viewLifecycleOwner.lifecycleScope.launch {
            val ok = withContext(Dispatchers.IO) {
                runCatching {
                    val bytes = snapshot.bytes()
                    PadProfile.read(bytes.inputStream())
                    requireNotNull(resolver.openOutputStream(uri, "wt")).use { it.write(bytes) }
                }.isSuccess
            }
            message(if (ok) R.string.gp_pad_saved else R.string.gp_pad_error)
        }
    }

    private val import = host.registerForActivityResult(ActivityResultContracts.OpenDocument().locatedIn("pad")) { uri ->
        if (uri == null) return@registerForActivityResult
        val resolver = context.contentResolver
        host.viewLifecycleOwner.lifecycleScope.launch {
            val profile = withContext(Dispatchers.IO) {
                runCatching {
                    requireNotNull(resolver.openInputStream(uri)).use { PadProfile.read(it) }
                }.getOrNull()
            }
            if (profile == null) {
                message(R.string.gp_pad_error)
                return@launch
            }
            dialog().setTitle(R.string.gp_pad_import)
                .setMessage(host.getString(R.string.gp_pad_replace, scope()))
                .setNegativeButton(android.R.string.cancel, null)
                .setPositiveButton(android.R.string.ok) { _, _ ->
                    profile.applyTo(settings())
                    changed()
                }.show()
        }
    }

    private fun scope() = host.getString(
        if (settings().isPerApp()) R.string.gp_pad_game else R.string.gp_pad_global
    )

    private fun rules() = runCatching { PadRules.decode(settings().get(key)) }
        .getOrDefault(emptyList())

    private fun save(items: List<Rule>) {
        settings().setBySettingsContext(key, PadRules.encode(items))
        changed()
    }

    private fun changed() {
        host.onSettingChanged()
        host.loadSettingsList()
        show()
    }

    private fun name(code: Int) = when {
        code == 104 -> "ZL / L2"
        code == 105 -> "ZR / R2"
        code > 0 -> GamepadHelper.getButtonName(code)
        else -> GamepadHelper.getAxisName(PadRules.axisId(code), PadRules.direction(code))
    }

    private fun label(rule: Rule): String {
        val buttons = rule.targets.joinToString(" + ") { PadRules.buttons.getValue(it) }
        val speed = if (rule.mode == Mode.RAPID) " ${rule.hz} Hz" else ""
        return "${name(rule.source)} → $buttons · ${modes[rule.mode.ordinal]}$speed"
    }

    fun show() {
        val items = rules()
        val rows = mutableListOf<Pair<String, () -> Unit>>()
        fun row(id: Int, action: () -> Unit) { rows.add(host.getString(id) to action) }
        if (items.size < PadRules.LIMIT) row(R.string.gp_pad_add) { capture() }
        for (item in items) rows.add(label(item) to { edit(item.source, item) })
        row(R.string.gp_pad_export) { export.launch("GP-Gamepad.txt") }
        row(R.string.gp_pad_import) { import.launch(arrayOf("*/*")) }
        if (items.isNotEmpty()) row(R.string.gp_pad_clear) {
            dialog().setMessage(R.string.gp_pad_clear_confirm)
                .setPositiveButton(android.R.string.ok) { _, _ -> save(emptyList()) }
                .setNegativeButton(android.R.string.cancel) { _, _ -> show() }.show()
        }
        if (settings().isPerApp() && settings().hasOverride(key)) row(R.string.gp_pad_inherit) {
            dialog().setMessage(R.string.gp_pad_inherit_confirm)
                .setPositiveButton(android.R.string.ok) { _, _ ->
                    settings().clearOverride(key)
                    changed()
                }.setNegativeButton(android.R.string.cancel) { _, _ -> show() }.show()
        }
        dialog().setTitle(host.getString(R.string.gp_pad_heading, scope()))
            .setItems(rows.map { it.first }.toTypedArray()) { _, index -> rows[index].second() }
            .setPositiveButton(android.R.string.ok, null)
            .setNeutralButton(R.string.gp_pad_help) { _, _ ->
                dialog().setMessage(R.string.gp_pad_instructions)
                    .setPositiveButton(android.R.string.ok) { _, _ -> show() }.show()
            }.show()
    }

    private fun capture() {
        // Wait for release to keep the same press from selecting an item in the next dialog.
        val prompt = object : AlertDialog(context) {
            var pending: Int? = null
            private fun accept(code: Int) {
                if (!isShowing) return
                dismiss()
                val source = PadRules.canonical(code)
                edit(source, rules().find { it.source == source })
            }

            override fun dispatchKeyEvent(event: KeyEvent): Boolean {
                if (event.keyCode == KeyEvent.KEYCODE_BACK) return super.dispatchKeyEvent(event)
                val code = event.keyCode.takeIf { it != 0 } ?: event.scanCode
                if (code !in 1..65535 || code == 4) return super.dispatchKeyEvent(event)
                if (event.action == KeyEvent.ACTION_UP && !event.isCanceled) accept(code)
                return true
            }

            override fun dispatchGenericMotionEvent(event: MotionEvent): Boolean {
                val device = event.device
                if (device == null || !event.isFromSource(InputDevice.SOURCE_CLASS_JOYSTICK) ||
                    event.actionMasked != MotionEvent.ACTION_MOVE
                ) return super.dispatchGenericMotionEvent(event)
                for (range in device.motionRanges) {
                    val axis = range.axis
                    if (axis !in 0..63 || range.source and InputDevice.SOURCE_CLASS_JOYSTICK == 0) continue
                    val value = GamepadHelper.scaleAxis(device, axis, event.getAxisValue(axis))
                    val last = pending
                    if (last == null && abs(value) > 0.55f) {
                        pending = PadRules.axis(axis, if (value > 0) 1 else -1)
                    } else if (last != null && axis == PadRules.axisId(last) &&
                        value * PadRules.direction(last) < 0.35f
                    ) {
                        accept(last)
                        break
                    }
                }
                return true
            }
        }
        prompt.setTitle(R.string.gp_pad_add)
        prompt.setMessage(host.getString(R.string.gp_pad_capture))
        prompt.setButton(AlertDialog.BUTTON_NEGATIVE, host.getString(android.R.string.cancel)) { _, _ -> show() }
        prompt.show()
    }

    private fun edit(source: Int, old: Rule?) {
        val buttons = PadRules.buttons.keys.toList()
        val selected = BooleanArray(buttons.size) { old?.targets?.contains(buttons[it]) == true }
        val builder = dialog().setTitle(old?.let(::label) ?: name(source))
            .setMultiChoiceItems(PadRules.buttons.values.toTypedArray(), selected) { _, i, checked ->
                selected[i] = checked
            }
            .setPositiveButton(R.string.gp_pad_action, null)
            .setNegativeButton(android.R.string.cancel) { _, _ -> show() }
        if (old != null) builder.setNeutralButton(R.string.gp_pad_remove) { _, _ ->
            save(rules().filterNot { it.source == source })
        }
        val picker = builder.show()
        picker.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener {
            val targets = buttons.filterIndexed { index, _ -> selected[index] }
            if (targets.isEmpty()) {
                message(R.string.gp_pad_empty)
            } else {
                picker.dismiss()
                selectMode(source, targets, old)
            }
        }
    }

    private fun selectMode(source: Int, targets: List<Int>, old: Rule?) {
        val draft = Rule(source, old?.mode ?: Mode.HOLD, old?.hz ?: 8, targets)
        fun commit(rule: Rule) = save(rules().filterNot { it.source == source } + rule)
        dialog().setTitle(R.string.gp_pad_action)
            .setSingleChoiceItems(modes, draft.mode.ordinal) { choice, index ->
                choice.dismiss()
                val rule = draft.copy(mode = Mode.entries[index])
                if (rule.mode != Mode.RAPID) {
                    commit(rule)
                } else {
                    val rates = (2..15).map { "$it Hz" }.toTypedArray()
                    dialog().setTitle(R.string.gp_pad_speed)
                        .setSingleChoiceItems(rates, rule.hz - 2) { speed, position ->
                            speed.dismiss()
                            commit(rule.copy(hz = position + 2))
                        }.setNegativeButton(android.R.string.cancel) { _, _ -> show() }.show()
                }
            }.setNegativeButton(android.R.string.cancel) { _, _ -> show() }.show()
    }
}
