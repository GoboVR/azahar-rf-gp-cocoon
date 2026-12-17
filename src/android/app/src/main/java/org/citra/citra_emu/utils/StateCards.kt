// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

package org.citra.citra_emu.utils

import android.content.Context
import android.view.LayoutInflater
import android.widget.TextView
import androidx.appcompat.app.AlertDialog
import androidx.core.view.isVisible
import com.google.android.material.button.MaterialButton
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import java.text.DateFormat
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.cancelChildren
import kotlinx.coroutines.launch
import org.citra.citra_emu.NativeLibrary
import org.citra.citra_emu.NativeLibrary.SaveStateInfo
import org.citra.citra_emu.R
import org.citra.citra_emu.databinding.GpStateCardBinding
import org.citra.citra_emu.databinding.GpStatePickerBinding

object StateCards {
    fun show(
        context: Context,
        title: Long,
        states: Array<out SaveStateInfo>,
        saving: Boolean = false,
        loadOnly: Boolean = false,
        onDismiss: () -> Unit = {},
        choose: (Boolean, Int, SaveStateInfo?) -> Unit
    ): AlertDialog {
        val builder = MaterialAlertDialogBuilder(context)
        val inflater = LayoutInflater.from(builder.context)
        val ui = GpStatePickerBinding.inflate(inflater)
        val dialog = builder.setView(ui.root)
            .setTitle(if (loadOnly) R.string.emulation_load_state else R.string.savestates)
            .setNegativeButton(android.R.string.cancel, null).create()
        val scope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)
        var confirmation: AlertDialog? = null
        dialog.setOnDismissListener {
            confirmation?.dismiss()
            scope.cancel()
            ui.cards.removeAllViews()
            onDismiss()
        }

        val slots = 0 until NativeLibrary.SAVESTATE_SLOT_COUNT
        val bySlot = states.associateBy { it.slot }
        val (current, history) = states.sortedByDescending { it.time }.partition { it.slot in slots }
        val latest = current.firstOrNull { it.isReadable && it.time != null }
        val date = DateFormat.getDateTimeInstance(DateFormat.SHORT, DateFormat.MEDIUM)
        fun addCard(request: Int, save: Boolean) {
            val state = bySlot[request]
            val slot = state?.baseSlot ?: request
            val card = GpStateCardBinding.inflate(inflater, ui.cards, true)
            val name = if (slot == NativeLibrary.QUICKSAVE_SLOT) {
                context.getString(R.string.emulation_quicksave_slot)
            } else context.getString(R.string.emulation_empty_state_slot, slot)
            card.slotTitle.text = when {
                state?.isRecovery == true && (request ushr 8) == 1 -> context.getString(R.string.state_backup_label, name)
                state?.isRecovery == true -> context.getString(R.string.state_previous_label, name)
                request !in slots -> context.getString(R.string.state_legacy_label, name)
                state != null && state === latest -> context.getString(R.string.gp_latest, name)
                else -> name
            }
            card.slotDetail.text = when {
                state == null -> context.getString(R.string.gp_empty)
                state.buildMismatch -> context.getString(R.string.gp_incompatible)
                !state.isReadable -> context.getString(R.string.gp_unavailable)
                else -> state.time?.let { date.format(it) }.orEmpty()
            }
            if (state?.isReadable == false || (!save && state == null)) {
                card.root.isEnabled = false
                card.root.isFocusable = false
                card.root.alpha = 0.65f
                return
            }
            if (state != null) scope.launch {
                StatePreviews.load(context, title, state.token)?.let { card.preview.setImageBitmap(it) }
            }
            card.root.setOnClickListener {
                fun submit() {
                    if (!dialog.isShowing) return
                    dialog.dismiss()
                    choose(save, request, state)
                }
                if (save && state != null) {
                    confirmation = MaterialAlertDialogBuilder(context)
                        .setTitle(R.string.gp_confirm_overwrite)
                        .setMessage(state.label(context))
                        .setPositiveButton(R.string.gp_overwrite) { _, _ -> submit() }
                        .setNegativeButton(android.R.string.cancel, null).show()
                } else submit()
            }
        }

        fun render(save: Boolean) {
            scope.coroutineContext.cancelChildren()
            ui.cards.removeAllViews()
            ui.scroll.scrollTo(0, 0)
            if (save) {
                slots.forEach { addCard(it, true) }
                return
            }
            if (states.isEmpty()) ui.cards.addView(TextView(inflater.context).apply {
                setText(R.string.no_savestates)
                gravity = android.view.Gravity.CENTER
                setPadding(0, 32, 0, 32)
            })
            current.forEach { addCard(it.slot, false) }
            if (history.isEmpty()) return
            val toggle = MaterialButton(inflater.context, null, com.google.android.material.R.attr.materialButtonOutlinedStyle)
            ui.cards.addView(toggle)
            val start = ui.cards.childCount
            fun expand(expanded: Boolean) {
                toggle.text = if (expanded) context.getString(R.string.gp_hide_history)
                    else context.getString(R.string.gp_history, history.size)
                if (expanded && ui.cards.childCount == start) history.forEach { addCard(it.slot, false) }
                for (index in start until ui.cards.childCount) ui.cards.getChildAt(index).isVisible = expanded
                toggle.setOnClickListener { expand(!expanded) }
            }
            expand(current.none { it.isReadable })
        }
        ui.tabs.isVisible = !loadOnly
        ui.tabs.check(if (saving && !loadOnly) R.id.save_tab else R.id.load_tab)
        ui.tabs.addOnButtonCheckedListener { _, id, checked ->
            if (checked && !loadOnly) render(id == R.id.save_tab)
        }
        render(saving && !loadOnly)
        dialog.show()
        return dialog
    }
}
