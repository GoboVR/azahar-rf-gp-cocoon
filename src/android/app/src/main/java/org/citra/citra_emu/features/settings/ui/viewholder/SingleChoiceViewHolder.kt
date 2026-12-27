// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

package org.citra.citra_emu.features.settings.ui.viewholder

import android.view.View
import org.citra.citra_emu.R
import org.citra.citra_emu.databinding.ListItemSettingBinding
import org.citra.citra_emu.features.settings.model.IntSetting
import org.citra.citra_emu.features.settings.model.view.SettingsItem
import org.citra.citra_emu.features.settings.model.view.SingleChoiceSetting
import org.citra.citra_emu.features.settings.model.view.StringSingleChoiceSetting
import org.citra.citra_emu.features.settings.ui.SettingsAdapter

class SingleChoiceViewHolder(val binding: ListItemSettingBinding, adapter: SettingsAdapter) :
    SettingViewHolder<SettingsItem>(binding.root, adapter) {
    override lateinit var setting: SettingsItem

    override fun bind(item: SettingsItem) {
        setting = item
        binding.textSettingName.setText(item.nameId)
        if (item.descriptionId != 0) {
            binding.textSettingDescription.visibility = View.VISIBLE
            binding.textSettingDescription.setText(item.descriptionId)
        } else {
            binding.textSettingDescription.visibility = View.GONE
        }
        binding.textSettingValue.visibility = View.VISIBLE
        binding.textSettingValue.text = getTextSetting()

        if (setting.isActive) {
            binding.textSettingName.alpha = 1f
            binding.textSettingDescription.alpha = 1f
            binding.textSettingValue.alpha = 1f
        } else {
            binding.textSettingName.alpha = 0.5f
            binding.textSettingDescription.alpha = 0.5f
            binding.textSettingValue.alpha = 0.5f
        }

        showGlobalMessageIfNeeded(binding.messageUseGlobal)
    }

    private fun getTextSetting(): String {
        when (val item = setting) {
            is SingleChoiceSetting -> {
                val resMgr = binding.textSettingDescription.context.resources
                val key = item.setting as? IntSetting
                if (key != null && item.settings.isPerApp()) {
                    when (key) {
                        IntSetting.TEXTURE_SAMPLING, IntSetting.TEXTURE_FILTER,
                        IntSetting.GP_BASE_SAMPLING, IntSetting.GP_FONT_MODE,
                        IntSetting.GP_SPRITE_MODE, IntSetting.GP_AI_MODE ->
                            return textureValue(item, key)
                        else -> Unit
                    }
                }
                item.values(resMgr)?.forEachIndexed { i: Int, value: Int ->
                    if (value == item.selectedValue) {
                        return item.choices(resMgr)[i]
                    }
                }
                return ""
            }

            is StringSingleChoiceSetting -> {
                item.values?.forEachIndexed { i: Int, value: String ->
                    if (value == item.selectedValue) {
                        return item.choices[i]
                    }
                }
                return ""
            }

            else -> return ""
        }
    }

    private fun textureValue(item: SingleChoiceSetting, key: IntSetting): String {
        val context = binding.root.context
        // The in-game picker can omit GP, but the global value may still be GP.
        val values = context.resources.getIntArray(item.valuesId)
        val names = context.resources.getStringArray(item.choicesId)
        fun label(value: Int) = names.getOrNull(values.indexOf(value)).orEmpty()
        val settings = item.settings
        val current = item.selectedValue
        val global = settings.getGlobalOrDefault(key)
        return when {
            settings.hasOverride(key) ->
                context.getString(R.string.gp_value_with_global, label(current), label(global))
            settings.isLegacyDerived(key) ->
                context.getString(R.string.gp_value_from_legacy, label(current))
            key == IntSetting.TEXTURE_SAMPLING && current != global ->
                context.getString(R.string.gp_value_from_filter, label(current), label(global))
            else -> context.getString(R.string.gp_value_inherited, label(current))
        }
    }

    override fun onClick(clicked: View) {
        if (!setting.isEditable || !setting.isEnabled) {
            adapter.onClickDisabledSetting(!setting.isEditable, setting.disabledMessage)
            return
        }

        if (setting is SingleChoiceSetting) {
            adapter.onSingleChoiceClick(
                (setting as SingleChoiceSetting),
                bindingAdapterPosition
            )
        } else if (setting is StringSingleChoiceSetting) {
            adapter.onStringSingleChoiceClick(
                (setting as StringSingleChoiceSetting),
                bindingAdapterPosition
            )
        }
    }

    override fun onLongClick(clicked: View): Boolean {
        if (setting.isActive) {
            return adapter.onLongClick(setting.setting!!, bindingAdapterPosition)
        } else {
            adapter.onClickDisabledSetting(!setting.isEditable, setting.disabledMessage)
        }
        return false
    }
}
