// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

package org.citra.citra_emu.features.settings.ui

import android.content.DialogInterface
import android.widget.ArrayAdapter
import androidx.annotation.StringRes
import androidx.core.text.bold
import androidx.core.text.buildSpannedString
import androidx.core.text.scale
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import org.citra.citra_emu.R

/** Only annotate the dialog. The settings list and quick buttons keep the short selected label. */
internal fun MaterialAlertDialogBuilder.setChoicesWithHints(
    @StringRes title: Int,
    choices: Array<String>,
    selected: Int,
    listener: DialogInterface.OnClickListener
): MaterialAlertDialogBuilder {
    val hints = when (title) {
        R.string.gp_base_sampling -> R.array.gp_base_hints
        R.string.gp_font_mode -> R.array.gp_font_hints
        R.string.gp_sprite_mode -> R.array.gp_sprite_hints
        R.string.gp_ai_mode -> R.array.gp_ai_hints
        R.string.texture_sampling_name -> R.array.gp_sampling_hints
        R.string.texture_filter_name -> R.array.gp_filter_hints
        R.string.screen_upscaling -> R.array.gp_upscaling_hints
        else -> return setSingleChoiceItems(choices, selected, listener)
    }
    val notes = context.resources.getStringArray(hints)
    val rows = choices.mapIndexed { index, label ->
        buildSpannedString {
            bold { append(label) }
            append('\n')
            scale(0.84f) { append(notes[index]) }
        }
    }
    return setSingleChoiceItems(ArrayAdapter(context, R.layout.gp_menu_choice, rows), selected, listener)
}
