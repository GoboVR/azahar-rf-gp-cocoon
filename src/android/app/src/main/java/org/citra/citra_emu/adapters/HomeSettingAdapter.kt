// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

package org.citra.citra_emu.adapters

import android.text.TextUtils
import android.view.LayoutInflater
import android.view.View
import android.view.ViewGroup
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.res.ResourcesCompat
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleOwner
import androidx.lifecycle.lifecycleScope
import androidx.lifecycle.repeatOnLifecycle
import androidx.recyclerview.widget.RecyclerView
import kotlinx.coroutines.Job
import org.citra.citra_emu.databinding.ListItemSettingsHeaderBinding
import org.citra.citra_emu.model.HomeHeading
import org.citra.citra_emu.model.HomeRow
import kotlinx.coroutines.launch
import org.citra.citra_emu.databinding.CardHomeOptionBinding
import org.citra.citra_emu.fragments.MessageDialogFragment
import org.citra.citra_emu.model.HomeSetting

class HomeSettingAdapter(
    private val activity: AppCompatActivity,
    private val viewLifecycle: LifecycleOwner,
    private val options: List<HomeRow>
) : RecyclerView.Adapter<RecyclerView.ViewHolder>(), View.OnClickListener {
    private class Heading(val binding: ListItemSettingsHeaderBinding) :
        RecyclerView.ViewHolder(binding.root)

    override fun getItemViewType(position: Int) = if (options[position] is HomeHeading) 1 else 0

    override fun onCreateViewHolder(parent: ViewGroup, viewType: Int): RecyclerView.ViewHolder {
        val inflater = LayoutInflater.from(parent.context)
        if (viewType == 1) return Heading(ListItemSettingsHeaderBinding.inflate(inflater, parent, false))
        val binding = CardHomeOptionBinding.inflate(inflater, parent, false)
        binding.root.setOnClickListener(this)
        return HomeOptionViewHolder(binding)
    }

    override fun getItemCount(): Int = options.size

    override fun onBindViewHolder(holder: RecyclerView.ViewHolder, position: Int) {
        when (val row = options[position]) {
            is HomeHeading -> (holder as Heading).binding.apply {
                textHeaderName.setText(row.titleId)
                textHeaderName.isAccessibilityHeading = true
                textHeaderDescription.visibility = View.GONE
            }
            is HomeSetting -> (holder as HomeOptionViewHolder).bind(row)
        }
    }

    override fun onViewRecycled(holder: RecyclerView.ViewHolder) {
        (holder as? HomeOptionViewHolder)?.detailsJob?.cancel()
    }

    override fun onClick(view: View) {
        val holder = view.tag as HomeOptionViewHolder
        if (holder.option.isEnabled.invoke()) {
            holder.option.onClick.invoke()
        } else {
            MessageDialogFragment.newInstance(
                holder.option.disabledTitleId,
                holder.option.disabledMessageId
            ).show(activity.supportFragmentManager, MessageDialogFragment.TAG)
        }
    }

    inner class HomeOptionViewHolder(val binding: CardHomeOptionBinding) :
        RecyclerView.ViewHolder(binding.root) {
        lateinit var option: HomeSetting
        var detailsJob: Job? = null

        init {
            itemView.tag = this
        }

        fun bind(option: HomeSetting) {
            this.option = option

            binding.optionTitle.text = activity.resources.getString(option.titleId)
            binding.optionDescription.text = activity.resources.getString(option.descriptionId)
            binding.optionIcon.setImageDrawable(
                ResourcesCompat.getDrawable(
                    activity.resources,
                    option.iconId,
                    activity.theme
                )
            )

            detailsJob?.cancel()
            updateOptionDetails(option.details.value)
            binding.optionDetail.ellipsize = TextUtils.TruncateAt.MARQUEE
            binding.optionDetail.isSelected = true
            detailsJob = viewLifecycle.lifecycleScope.launch {
                viewLifecycle.repeatOnLifecycle(Lifecycle.State.STARTED) {
                    option.details.collect { updateOptionDetails(it) }
                }
            }

            if (option.isEnabled.invoke()) {
                binding.optionTitle.alpha = 1f
                binding.optionDescription.alpha = 1f
                binding.optionIcon.alpha = 1f
            } else {
                binding.optionTitle.alpha = 0.5f
                binding.optionDescription.alpha = 0.5f
                binding.optionIcon.alpha = 0.5f
            }
        }

        private fun updateOptionDetails(detailString: String) {
            binding.optionDetail.text = detailString
            binding.optionDetail.visibility =
                if (detailString != "") View.VISIBLE else View.GONE
        }
    }
}
