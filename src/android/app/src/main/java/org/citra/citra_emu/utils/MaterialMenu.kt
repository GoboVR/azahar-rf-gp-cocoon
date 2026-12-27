// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

package org.citra.citra_emu.utils

import android.content.Context
import android.view.LayoutInflater
import android.view.Menu
import android.view.MenuItem
import android.view.View
import android.view.ViewGroup
import android.widget.BaseAdapter
import android.widget.CheckedTextView
import android.widget.TextView
import androidx.core.view.children
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import org.citra.citra_emu.R

// Resolve from the host theme so the same widgets keep their usual styling in the library.
internal fun View.applyMenuHighlight() {
    val value = android.util.TypedValue()
    if (context.theme.resolveAttribute(R.attr.gpMenuHighlight, value, true) && value.resourceId != 0) {
        foreground = context.getDrawable(value.resourceId)
    }
}

/** Keep menu IDs, visibility and checked state from the existing menu resources. */
fun Menu.showMaterial(
    context: Context,
    title: CharSequence,
    singleChoice: Boolean = false,
    onItem: (MenuItem) -> Boolean
) {
    val items = children.filter { it.isVisible }.toList()
    if (items.isEmpty()) return
    val builder = MaterialAlertDialogBuilder(context).setTitle(title)
        .setNegativeButton(android.R.string.cancel, null)
    fun choose(index: Int) {
        val item = items[index]
        if (!item.isEnabled) return
        val child = item.subMenu
        if (child != null) {
            child.showMaterial(context, item.title ?: "", true, onItem)
        } else onItem(item)
    }
    if (singleChoice && items.all { it.isEnabled && it.isCheckable }) {
        builder.setSingleChoiceItems(items.map { it.title ?: "" }.toTypedArray(), items.indexOfFirst { it.isChecked }) { d, i ->
            d.dismiss()
            choose(i)
        }
    } else {
        val adapter = object : BaseAdapter() {
            override fun getCount() = items.size
            override fun getItem(position: Int) = items[position]
            override fun getItemId(position: Int) = position.toLong()
            override fun areAllItemsEnabled() = false
            override fun isEnabled(position: Int) = items[position].isEnabled
            override fun getViewTypeCount() = 3
            override fun getItemViewType(position: Int) = when {
                !items[position].isCheckable -> 0
                singleChoice && items[position].groupId != 0 -> 1
                else -> 2
            }

            override fun getView(position: Int, convertView: View?, parent: ViewGroup): View {
                val item = items[position]
                val layout = when (getItemViewType(position)) {
                    1 -> android.R.layout.simple_list_item_single_choice
                    2 -> android.R.layout.simple_list_item_multiple_choice
                    else -> android.R.layout.simple_list_item_1
                }
                val row = (convertView ?: LayoutInflater.from(parent.context)
                    .inflate(layout, parent, false).apply { applyMenuHighlight() }) as TextView
                row.text = if (item.hasSubMenu()) "${item.title}  ›" else item.title
                row.isEnabled = item.isEnabled
                if (row is CheckedTextView) row.isChecked = item.isChecked
                return row
            }
        }
        builder.setAdapter(adapter) { _, i -> choose(i) }
    }
    builder.show()
}
