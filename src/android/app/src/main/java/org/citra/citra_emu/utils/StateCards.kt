// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

package org.citra.citra_emu.utils

import android.content.Context
import android.graphics.Rect
import android.text.InputFilter
import android.view.Gravity
import android.view.LayoutInflater
import android.view.MotionEvent
import android.view.View
import android.view.ViewConfiguration
import android.widget.FrameLayout
import android.widget.TextView
import android.widget.Toast
import androidx.appcompat.app.AlertDialog
import androidx.appcompat.widget.AppCompatEditText
import androidx.core.view.isVisible
import com.google.android.material.button.MaterialButton
import com.google.android.material.checkbox.MaterialCheckBox
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import java.text.DateFormat
import kotlin.math.abs
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.cancelChildren
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.citra.citra_emu.NativeLibrary
import org.citra.citra_emu.NativeLibrary.SaveStateInfo
import org.citra.citra_emu.R
import org.citra.citra_emu.databinding.GpStateCardBinding
import org.citra.citra_emu.databinding.GpStatePickerBinding

internal class StateCards(
    private val context: Context,
    private val title: Long,
    states: Array<out SaveStateInfo>,
    private val generation: Long = 0L,
    private val session: EmulationSession? = null
) {
    private val loadOnly = generation == 0L
    private val slots = 0 until NativeLibrary.SAVESTATE_SLOT_COUNT
    private val bySlot = states.associateBy { it.slot }.toMutableMap()
    private val names = context.getSharedPreferences("gp_state_names", Context.MODE_PRIVATE)
    private val date = DateFormat.getDateTimeInstance(DateFormat.SHORT, DateFormat.MEDIUM)
    private val builder = MaterialAlertDialogBuilder(context)
    private val inflater = LayoutInflater.from(builder.context)
    private val ui = GpStatePickerBinding.inflate(inflater)
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)
    private val previews = SupervisorJob(scope.coroutineContext[kotlinx.coroutines.Job])
    private val dialog = builder.setView(ui.root)
        .setTitle(if (loadOnly) R.string.emulation_load_state else R.string.savestates)
        .setNegativeButton(android.R.string.cancel, null).create()
    private var confirmation: AlertDialog? = null
    private var selected: GpStateCardBinding? = null
    private var historyOpen = false
    private lateinit var choose: (Boolean, Int, SaveStateInfo?) -> Boolean

    fun show(
        saving: Boolean = false,
        onDismiss: () -> Unit,
        choose: (Boolean, Int, SaveStateInfo?) -> Boolean
    ): AlertDialog {
        this.choose = choose
        dialog.setOnDismissListener {
            confirmation?.dismiss()
            scope.cancel()
            ui.cards.removeAllViews()
            onDismiss()
        }
        ui.tabs.isVisible = !loadOnly
        ui.loadTab.isEnabled = session?.manualPause != true
        ui.tabs.check(if (saving && !loadOnly) R.id.save_tab else R.id.load_tab)
        ui.tabs.addOnButtonCheckedListener { _, _, checked ->
            if (checked) render()
        }
        render()
        dialog.show()
        return dialog
    }

    private fun render(keepPosition: Boolean = false) {
        val y = if (keepPosition) ui.scroll.scrollY else 0
        previews.cancelChildren()
        selected = null
        ui.cards.removeAllViews()
        val save = ui.saveTab.isChecked
        ui.saveTab.setIconResource(if (save) R.drawable.ic_check else 0)
        ui.loadTab.setIconResource(if (save) 0 else R.drawable.ic_check)
        val (current, history) = bySlot.values.sortedByDescending { it.time }.partition { it.slot in slots }
        val latest = current.firstOrNull { it.isReadable && it.time != null }
        if (save) {
            slots.forEach { addCard(it, true, latest) }
        } else {
            if (bySlot.isEmpty()) ui.cards.addView(TextView(inflater.context).apply {
                setText(R.string.no_savestates)
                gravity = Gravity.CENTER
                setPadding(0, 32, 0, 32)
            })
            current.forEach { addCard(it.slot, false, latest) }
            if (history.isNotEmpty()) addHistory(history, current.none { it.isReadable })
        }
        ui.scroll.post { ui.scroll.scrollTo(0, y) }
    }

    private fun addHistory(history: List<SaveStateInfo>, onlyHistory: Boolean) {
        val toggle = MaterialButton(inflater.context, null, com.google.android.material.R.attr.materialButtonOutlinedStyle)
        toggle.applyMenuHighlight()
        ui.cards.addView(toggle)
        val start = ui.cards.childCount
        fun expand(expanded: Boolean) {
            historyOpen = expanded
            toggle.text = if (expanded) context.getString(R.string.gp_hide_history)
                else context.getString(R.string.gp_history, history.size)
            if (expanded && ui.cards.childCount == start) history.forEach { addCard(it.slot, false, null) }
            for (index in start until ui.cards.childCount) ui.cards.getChildAt(index).isVisible = expanded
        }
        toggle.setOnClickListener { expand(!historyOpen) }
        expand(historyOpen || onlyHistory)
    }

    private fun select(card: GpStateCardBinding) {
        if (selected === card) return
        selected?.apply {
            root.isActivated = false
            actions.isVisible = false
        }
        selected = card
        card.root.isActivated = true
    }

    private fun addCard(request: Int, save: Boolean, latest: SaveStateInfo?) {
        val state = bySlot[request]
        val slot = state?.baseSlot ?: request
        val card = GpStateCardBinding.inflate(inflater, ui.cards, true)
        val name = if (slot == NativeLibrary.QUICKSAVE_SLOT) {
            context.getString(R.string.emulation_quicksave_slot)
        } else context.getString(R.string.emulation_empty_state_slot, slot)
        val label = when {
            state?.isRecovery == true && (request ushr 8) == 1 -> context.getString(R.string.state_backup_label, name)
            state?.isRecovery == true -> context.getString(R.string.state_previous_label, name)
            request !in slots -> context.getString(R.string.state_legacy_label, name)
            state != null && state === latest -> context.getString(R.string.gp_latest, name)
            else -> name
        }
        card.slotTitle.text = label
        val timestamp = state?.time?.let { date.format(it) }.orEmpty()
        card.slotDetail.text = when {
            state == null -> context.getString(R.string.gp_empty)
            state.buildMismatch -> context.getString(R.string.gp_incompatible)
            !state.isReadable -> context.getString(R.string.gp_unavailable)
            state.revisionMismatch -> context.getString(R.string.gp_state_revision, timestamp)
            else -> timestamp
        }
        if (state?.unavailable == true || (!save && state == null)) {
            card.root.isEnabled = false
            card.root.isFocusable = false
            card.root.alpha = 0.65f
            return
        }
        val focus = View.OnFocusChangeListener { _, focused -> if (focused) select(card) }
        card.root.onFocusChangeListener = focus
        card.root.cancelTapOnDrag()
        if (state != null && state.token > 1) {
            bindManagement(card, state, label, focus)
            scope.launch(previews) {
                StatePreviews.load(context, title, state.token)?.let { card.preview.setImageBitmap(it) }
            }
        }
        card.root.setOnClickListener {
            select(card)
            if (card.actions.isVisible) {
                card.actions.isVisible = false
                return@setOnClickListener
            }
            if (state?.isReadable == false) {
                card.manage.performClick()
                return@setOnClickListener
            }
            if (save && state != null && session?.skipsOverwrite(generation) != true) {
                val skip = MaterialCheckBox(inflater.context).apply {
                    applyMenuHighlight()
                    setText(R.string.gp_state_skip)
                    isVisible = session != null
                }
                confirmation = MaterialAlertDialogBuilder(context)
                    .setTitle(R.string.gp_confirm_overwrite)
                    .setMessage("${card.slotTitle.text}\n$timestamp")
                    .setView(inset(skip))
                    .setPositiveButton(R.string.gp_overwrite) { _, _ ->
                        if (submit(true, request, state) && skip.isChecked) session?.rememberOverwrite(generation)
                    }
                    .setNegativeButton(android.R.string.cancel, null).show()
            } else if (!save && state != null && state.riskFlags != 0) {
                val reason = state.warningSummary.ifEmpty {
                    context.getString(R.string.savestate_risk_default_reason)
                }
                confirmation = MaterialAlertDialogBuilder(context)
                    .setTitle(R.string.savestate_risk_dialog_title)
                    .setMessage(context.getString(R.string.savestate_risk_dialog_message, reason))
                    .setNegativeButton(android.R.string.cancel, null)
                    .setPositiveButton(R.string.savestate_load_anyway) { _, _ ->
                        submit(false, request, state)
                    }.show()
            } else submit(save, request, state)
        }
    }

    private fun submit(save: Boolean, request: Int, state: SaveStateInfo?): Boolean {
        if (!dialog.isShowing) return false
        dialog.dismiss()
        return choose(save, request, state)
    }

    private fun inset(view: View) = FrameLayout(inflater.context).apply {
        val padding = (24 * resources.displayMetrics.density).toInt()
        setPadding(padding, 0, padding, 0)
        addView(view, FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.WRAP_CONTENT)
    }

    private fun bindManagement(
        card: GpStateCardBinding, state: SaveStateInfo, label: String, focus: View.OnFocusChangeListener
    ) {
        // Keep the canonical .cst path. A replacement in the same slot must not inherit an old name.
        val key = "$title:${state.movieId}:${state.slot}"
        val prefix = "${state.token}:"
        var alias = names.getString(key, null)?.takeIf { it.startsWith(prefix) }?.removePrefix(prefix).orEmpty()
        fun updateLabel() {
            card.slotTitle.text = if (alias.isEmpty()) label else context.getString(R.string.gp_choice, label, alias)
            card.manage.contentDescription = context.getString(R.string.gp_state_manage, card.slotTitle.text)
        }
        updateLabel()
        card.manage.isVisible = true
        // A child inside the card is outside Android's directional focus search.
        card.root.id = View.generateViewId()
        if (context.resources.configuration.layoutDirection == View.LAYOUT_DIRECTION_RTL) {
            card.root.nextFocusLeftId = card.manage.id
            card.manage.nextFocusRightId = card.root.id
        } else {
            card.root.nextFocusRightId = card.manage.id
            card.manage.nextFocusLeftId = card.root.id
        }
        for (button in listOf(card.manage, card.rename, card.delete)) button.onFocusChangeListener = focus
        fun actions(open: Boolean) {
            select(card)
            card.actions.isVisible = open
            if (open && !card.root.isInTouchMode) card.rename.requestFocus()
            if (open) card.actions.post {
                card.actions.requestRectangleOnScreen(Rect(0, 0, card.actions.width, card.actions.height))
            }
        }
        card.manage.setOnClickListener { actions(!card.actions.isVisible) }
        card.rename.setOnClickListener {
            val field = AppCompatEditText(inflater.context).apply {
                setSingleLine()
                setHint(R.string.gp_state_name)
                filters = arrayOf(InputFilter.LengthFilter(40))
                setText(alias)
                selectAll()
            }
            confirmation = MaterialAlertDialogBuilder(context)
                .setTitle(R.string.gp_state_rename)
                .setMessage(label)
                .setView(inset(field))
                .setPositiveButton(android.R.string.ok) { _, _ ->
                    alias = field.text.toString().trim()
                    names.edit().putString(key, if (alias.isEmpty()) null else prefix + alias).apply()
                    updateLabel()
                    actions(false)
                }
                .setNegativeButton(android.R.string.cancel, null).show()
        }
        card.delete.setOnClickListener {
            val description = "${card.slotTitle.text}\n${card.slotDetail.text}"
            val prompt = MaterialAlertDialogBuilder(context)
                .setTitle(R.string.gp_state_delete)
                .setMessage(context.getString(R.string.gp_state_delete_detail, description))
                .setPositiveButton(R.string.delete, null)
                .setNegativeButton(android.R.string.cancel, null).show()
            confirmation = prompt
            prompt.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener {
                prompt.setCancelable(false)
                it.isEnabled = false
                prompt.getButton(AlertDialog.BUTTON_NEGATIVE).isEnabled = false
                scope.launch {
                    val deleted = withContext(Dispatchers.IO) {
                        NativeLibrary.deleteSaveState(title, state.movieId, state.slot, state.token, generation)
                    }
                    prompt.dismiss()
                    if (deleted) {
                        names.edit().remove(key).apply()
                        bySlot.remove(state.slot)
                        render(keepPosition = true)
                    }
                    Toast.makeText(context, if (deleted) R.string.gp_state_deleted
                        else R.string.gp_state_delete_failed, Toast.LENGTH_SHORT).show()
                }
            }
        }
    }
}

// Android can treat a drag that ends inside a wide card as a click.
private fun View.cancelTapOnDrag() {
    val slop = ViewConfiguration.get(context).scaledTouchSlop
    var startX = 0f
    var dragging = false
    setOnTouchListener { view, event ->
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                startX = event.x
                dragging = false
            }
            MotionEvent.ACTION_MOVE, MotionEvent.ACTION_UP -> {
                if (!dragging && abs(event.x - startX) > slop) {
                    dragging = true
                    val cancel = MotionEvent.obtain(event)
                    cancel.action = MotionEvent.ACTION_CANCEL
                    view.onTouchEvent(cancel)
                    cancel.recycle()
                }
            }
        }
        dragging
    }
}
