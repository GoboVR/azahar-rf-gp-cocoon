// Licensed under GPLv2 or any later version
package org.citra.citra_emu.fragments

import android.os.Bundle
import android.view.View
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.isVisible
import androidx.fragment.app.Fragment
import androidx.fragment.app.activityViewModels
import androidx.navigation.fragment.findNavController
import com.google.android.material.transition.MaterialSharedAxis
import org.citra.citra_emu.R
import org.citra.citra_emu.databinding.FragmentChangelogBinding
import org.citra.citra_emu.databinding.GpReleaseCardBinding
import org.citra.citra_emu.features.updatechecker.UpdateChecker
import org.citra.citra_emu.viewmodel.HomeViewModel

class ChangelogFragment : Fragment(R.layout.fragment_changelog) {
    private val homeViewModel: HomeViewModel by activityViewModels()
    private val expanded = mutableSetOf<String>()

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enterTransition = MaterialSharedAxis(MaterialSharedAxis.X, true)
        returnTransition = MaterialSharedAxis(MaterialSharedAxis.X, false)
        expanded.addAll(
            savedInstanceState?.getStringArray("expanded") ?: arrayOf(UpdateChecker.installedVersion)
        )
    }

    override fun onSaveInstanceState(outState: Bundle) {
        super.onSaveInstanceState(outState)
        outState.putStringArray("expanded", expanded.toTypedArray())
    }

    override fun onViewCreated(view: View, savedInstanceState: Bundle?) {
        homeViewModel.setNavigationVisibility(visible = false, animated = true)
        homeViewModel.setStatusBarShadeVisibility(visible = false)
        val binding = FragmentChangelogBinding.bind(view)
        binding.toolbar.setNavigationOnClickListener { findNavController().popBackStack() }
        ViewCompat.setOnApplyWindowInsetsListener(view) { root, insets ->
            val bars = insets.getInsets(
                WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout()
            )
            root.setPadding(bars.left, bars.top, bars.right, bars.bottom)
            insets
        }

        val history = resources.obtainTypedArray(R.array.gp_changelog)
        try {
            for (i in 0 until history.length()) {
                val (version, summary, notes) = resources.getTextArray(history.getResourceId(i, 0))
                val key = version.toString()
                val card = GpReleaseCardBinding.inflate(layoutInflater, binding.releases, false)
                card.version.text = version
                card.current.isVisible = key == UpdateChecker.installedVersion
                card.summary.text = summary
                card.notes.text = notes

                fun render() {
                    val open = key in expanded
                    card.notes.isVisible = open
                    card.chevron.rotation = if (open) 180f else 0f
                    ViewCompat.setStateDescription(
                        card.header,
                        getString(if (open) R.string.gp_history_open else R.string.gp_history_closed)
                    )
                }

                card.header.setOnClickListener {
                    if (!expanded.add(key)) expanded.remove(key)
                    render()
                }
                render()
                binding.releases.addView(card.root)
            }
        } finally {
            history.recycle()
        }
    }
}
