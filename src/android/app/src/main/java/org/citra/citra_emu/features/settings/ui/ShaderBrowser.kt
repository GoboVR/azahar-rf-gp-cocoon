// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

package org.citra.citra_emu.features.settings.ui

import android.content.Context
import android.view.LayoutInflater
import android.view.View
import android.view.ViewGroup
import android.widget.BaseAdapter
import android.widget.TextView
import androidx.appcompat.R as AppCompatR
import androidx.appcompat.app.AlertDialog
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import org.citra.citra_emu.R

/**
 * The post-processing shader picker: the user's own shaders (.glsl files in the shaders folder)
 * at the top, and beside them a RetroArch folder with libretro's shader pack, gone through like
 * folders (a folder opens on a tap, a parent entry goes back up; only folders with a preset in them or
 * further down are shown). Where the pack can be used but is not there, an entry downloads it.
 *
 * [shaders] are the user's shaders by name, [presets] the pack's presets as paths in it (null
 * where presets cannot be used or the pack is not there), [offerDownload] whether to offer the
 * pack's download. [onPicked] gets the shader and the preset chosen, at most one of them not
 * empty (both empty for none); [onDownload] is called for the download, the browser closed.
 * [startFolder] is a folder of the pack to open in, null for the current preset's.
 */
class ShaderBrowser(
    private val context: Context,
    private val shaders: List<String>,
    private val presets: List<String>?,
    private val offerDownload: Boolean,
    private val currentShader: String,
    private val currentPreset: String,
    startFolder: String?,
    private val onPicked: (shader: String, preset: String) -> Unit,
    private val onDownload: () -> Unit
) {
    private sealed class Entry(val label: String) {
        class Up(label: String) : Entry(label)
        class Folder(val path: String, label: String) : Entry(label)
        class Choice(label: String, val shader: String = "", val preset: String = "") : Entry(label)
        class Download(label: String) : Entry(label)
    }

    private val packName = context.getString(R.string.shader_folder_retroarch)
    private var entries: List<Entry> = emptyList()
    private lateinit var dialog: AlertDialog
    private val initialFolder = when {
        presets == null -> null
        startFolder != null -> startFolder
        else -> currentPreset.takeIf { it.isNotEmpty() && it in presets }
            ?.substringBeforeLast('/', "")
    }

    // Use the same themed rows as a normal single-choice dialog. Navigation
    // and download actions use its plain list row and never get a radio button.
    private val builder = MaterialAlertDialogBuilder(context)
    private val adapter = object : BaseAdapter() {
        private val inflater = LayoutInflater.from(builder.context)
        private val layouts = intArrayOf(
            AppCompatR.attr.listItemLayout,
            AppCompatR.attr.singleChoiceItemLayout
        ).let { attrs ->
            val style = builder.context.obtainStyledAttributes(
                null, attrs, AppCompatR.attr.alertDialogStyle, 0
            )
            val rows = intArrayOf(
                style.getResourceId(0, android.R.layout.simple_list_item_1),
                style.getResourceId(1, android.R.layout.simple_list_item_single_choice)
            )
            style.recycle()
            rows
        }

        override fun getCount() = entries.size
        override fun getItem(position: Int) = entries[position]
        override fun getItemId(position: Int) = position.toLong()
        override fun getViewTypeCount() = layouts.size
        override fun getItemViewType(position: Int) = if (getItem(position) is Entry.Choice) 1 else 0

        override fun getView(position: Int, convertView: View?, parent: ViewGroup): View {
            val row = convertView ?: inflater.inflate(layouts[getItemViewType(position)], parent, false)
            row.findViewById<TextView>(android.R.id.text1).text = getItem(position).label
            return row
        }
    }

    fun show() {
        dialog = builder
            .setTitle(R.string.post_processing_shader)
            .setSingleChoiceItems(adapter, -1) { _, position ->
                when (val entry = entries[position]) {
                    is Entry.Choice -> {
                        dialog.dismiss()
                        onPicked(entry.shader, entry.preset)
                    }
                    is Entry.Up -> open(if (folder.isNullOrEmpty()) null else folder?.substringBeforeLast('/', ""))
                    is Entry.Folder -> open(entry.path)
                    is Entry.Download -> {
                        dialog.dismiss()
                        onDownload()
                    }
                }
            }
            .setNegativeButton(android.R.string.cancel, null)
            .create()
        dialog.show()
        open(initialFolder)
    }

    private var folder: String? = null

    private fun open(path: String?) {
        folder = path
        dialog.setTitle(
            when {
                path == null -> context.getString(R.string.post_processing_shader)
                path.isEmpty() -> packName
                else -> "$packName/$path"
            }
        )
        entries = buildList {
            if (path != null) add(Entry.Up(context.getString(R.string.gp_shader_parent)))
            add(Entry.Choice(context.getString(R.string.post_processing_shader_none)))
            if (path == null) {
                for (shader in shaders.sortedBy { it.lowercase() }) {
                    add(Entry.Choice(shader, shader = shader))
                }
                if (presets != null) {
                    add(Entry.Folder("", "$packName ›"))
                } else if (offerDownload) {
                    add(Entry.Download(context.getString(R.string.shader_pack_download_item)))
                }
            } else {
                addAll(inPack(path))
            }
        }
        val checked = entries.indexOfFirst {
            it is Entry.Choice && it.shader == currentShader && it.preset == currentPreset
        }
        dialog.listView.apply {
            clearChoices()
            this@ShaderBrowser.adapter.notifyDataSetChanged()
            if (checked >= 0) setItemChecked(checked, true)
            setSelection(checked.coerceAtLeast(0))
        }
    }

    private fun inPack(path: String): List<Entry> {
        val prefix = if (path.isEmpty()) "" else "$path/"
        val folders = sortedSetOf(String.CASE_INSENSITIVE_ORDER)
        val here = mutableListOf<Entry.Choice>()
        for (preset in presets.orEmpty()) {
            if (!preset.startsWith(prefix)) continue
            val rest = preset.removePrefix(prefix)
            if (rest.contains('/')) {
                folders.add(rest.substringBefore('/'))
            } else {
                here.add(Entry.Choice(rest.removeSuffix(".slangp"), preset = preset))
            }
        }
        return buildList {
            folders.forEach { add(Entry.Folder(prefix + it, "$it ›")) }
            addAll(here.sortedBy { it.label.lowercase() })
            if (path.isEmpty()) {
                add(Entry.Download(context.getString(R.string.shader_pack_update_item)))
            }
        }
    }
}
