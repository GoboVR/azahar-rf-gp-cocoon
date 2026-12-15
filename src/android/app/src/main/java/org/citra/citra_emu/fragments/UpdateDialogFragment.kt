// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

package org.citra.citra_emu.fragments

import android.app.Dialog
import android.content.DialogInterface
import android.content.Intent
import android.net.Uri
import android.provider.Settings
import android.widget.Toast
import android.graphics.Typeface
import android.os.Bundle
import android.text.SpannableStringBuilder
import android.text.Spanned
import android.text.format.Formatter
import android.text.method.ScrollingMovementMethod
import android.text.style.StyleSpan
import android.view.View
import androidx.appcompat.app.AlertDialog
import androidx.fragment.app.DialogFragment
import androidx.fragment.app.FragmentManager
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.lifecycleScope
import androidx.lifecycle.repeatOnLifecycle
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import kotlinx.coroutines.launch
import org.citra.citra_emu.R
import org.citra.citra_emu.databinding.DialogUpdateBinding
import org.citra.citra_emu.features.updatechecker.GpRelease
import org.citra.citra_emu.features.updatechecker.UpdateChecker
import org.citra.citra_emu.features.updatechecker.UpdateChecker.Download
import org.citra.citra_emu.utils.BuildUtil

/**
 * The newer release a check found (UpdateChecker.available): its notes, scrolled, and its
 * download and install (the system installer asks the user then). A release candidate is labelled
 * as one and asked about before its download starts. The download shows its progress and can be
 * cancelled; it goes on when the dialog is made again (a turn of the screen).
 */
class UpdateDialogFragment : DialogFragment() {
    private var _binding: DialogUpdateBinding? = null
    private val binding get() = _binding!!

    private var release: GpRelease? = null

    override fun onCreateDialog(savedInstanceState: Bundle?): Dialog {
        BuildUtil.assertNotGooglePlay()
        // Null when the process was gone and the dialog comes back without its check: it closes
        val release = UpdateChecker.available.value
        this.release = release
        _binding = DialogUpdateBinding.inflate(layoutInflater)
        val appName = getString(R.string.app_name)
        binding.textInstalled.text =
            getString(R.string.update_installed, appName, UpdateChecker.installedVersion)
        binding.textCandidate.visibility =
            if (release?.candidate == true) View.VISIBLE else View.GONE
        binding.textNotes.text = notesText(
            release?.notes?.ifBlank { null } ?: getString(R.string.update_no_notes)
        )
        // The notes take what the dialog has left on a landscape handheld; a controller's up and
        // down scroll them when they have its focus
        binding.textNotes.maxHeight = (resources.displayMetrics.heightPixels * 0.35f).toInt()
        binding.textNotes.movementMethod = ScrollingMovementMethod()

        val dialog = MaterialAlertDialogBuilder(requireContext())
            .setTitle(
                getString(
                    if (release?.candidate == true) {
                        R.string.update_title_candidate
                    } else {
                        R.string.update_title
                    },
                    appName,
                    release?.name ?: ""
                )
            )
            .setView(binding.root)
            // Both set again when shown: a press must not close the dialog by itself
            .setPositiveButton(R.string.update_download, null)
            .setNegativeButton(R.string.update_later, null)
            .create()
        dialog.setOnShowListener {
            dialog.getButton(DialogInterface.BUTTON_POSITIVE).setOnClickListener { onDownload() }
            dialog.getButton(DialogInterface.BUTTON_NEGATIVE).setOnClickListener {
                if (UpdateChecker.download.value is Download.Running) {
                    UpdateChecker.cancelDownload()
                } else {
                    dismiss()
                }
            }
            show(UpdateChecker.download.value)
        }

        lifecycleScope.launch {
            repeatOnLifecycle(Lifecycle.State.STARTED) {
                if (this@UpdateDialogFragment.release == null) {
                    dismissAllowingStateLoss()
                    return@repeatOnLifecycle
                }
                UpdateChecker.download.collect { show(it) }
            }
        }
        return dialog
    }

    override fun onDestroyView() {
        super.onDestroyView()
        _binding = null
    }

    override fun onDismiss(dialog: DialogInterface) {
        super.onDismiss(dialog)
        UpdateChecker.resetDownload()
    }

    /** A release candidate's download is asked about first. */
    private fun onDownload() {
        val release = release ?: return
        val context = requireContext()
        if (!context.packageManager.canRequestPackageInstalls()) {
            MaterialAlertDialogBuilder(context)
                .setMessage(R.string.update_permission_needed)
                .setNegativeButton(android.R.string.cancel, null)
                .setPositiveButton(R.string.update_open_settings) { _, _ ->
                    try {
                        startActivity(Intent(
                            Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                            Uri.fromParts("package", context.packageName, null)
                        ))
                    } catch (_: RuntimeException) {
                        Toast.makeText(context, R.string.update_installer_unavailable, Toast.LENGTH_LONG).show()
                    }
                }.show()
            return
        }
        if (!release.candidate) {
            UpdateChecker.startDownload(requireContext(), release)
            return
        }
        MaterialAlertDialogBuilder(requireContext())
            .setTitle(R.string.update_candidate_warning_title)
            .setMessage(
                getString(
                    R.string.update_candidate_warning,
                    getString(R.string.app_name),
                    release.name
                )
            )
            .setPositiveButton(R.string.update_candidate_install) { _, _ ->
                UpdateChecker.startDownload(requireContext(), release)
            }
            .setNegativeButton(android.R.string.cancel, null)
            .show()
    }

    private fun show(state: Download) {
        val dialog = dialog as? AlertDialog ?: return
        val binding = _binding ?: return
        val positive = dialog.getButton(DialogInterface.BUTTON_POSITIVE) ?: return
        val negative = dialog.getButton(DialogInterface.BUTTON_NEGATIVE) ?: return
        val running = state is Download.Running || state == Download.Committing
        negative.isEnabled = state != Download.Committing
        isCancelable = !running
        binding.progressDownload.visibility = if (running) View.VISIBLE else View.GONE
        binding.textProgress.visibility = if (running) View.VISIBLE else View.GONE
        binding.textError.visibility = if (state is Download.Failed) View.VISIBLE else View.GONE
        positive.visibility = if (running) View.GONE else View.VISIBLE
        positive.setText(
            if (state is Download.Failed) R.string.update_retry else R.string.update_download
        )
        negative.setText(if (running) android.R.string.cancel else R.string.update_later)
        when (state) {
            is Download.Running -> {
                if (state.total > 0) {
                    val percent = (state.done * 100 / state.total).toInt().coerceIn(0, 100)
                    binding.progressDownload.isIndeterminate = false
                    binding.progressDownload.setProgressCompat(percent, true)
                    binding.textProgress.text = getString(
                        R.string.update_downloading_size,
                        percent,
                        Formatter.formatShortFileSize(requireContext(), state.done),
                        Formatter.formatShortFileSize(requireContext(), state.total)
                    )
                } else {
                    binding.progressDownload.isIndeterminate = true
                    binding.textProgress.setText(R.string.update_downloading)
                }
            }

            is Download.Failed -> binding.textError.text =
                getString(R.string.update_download_failed, state.reason)

            Download.Committing -> {
                binding.progressDownload.visibility = View.GONE
                binding.textProgress.setText(R.string.update_preparing_install)
            }

            Download.HandedOver -> dismissAllowingStateLoss()

            Download.Idle -> {}
        }
    }

    companion object {
        const val TAG = "UpdateDialogFragment"

        /** Shows the release UpdateChecker found, unless the dialog is open already. */
        fun showIfNotShown(manager: FragmentManager) {
            if (UpdateChecker.available.value == null || manager.isStateSaved ||
                manager.findFragmentByTag(TAG) != null
            ) {
                return
            }
            UpdateDialogFragment().show(manager, TAG)
        }

        /**
         * Release notes' Markdown, plainly: headings in bold, list items with a bullet, **bold**
         * spans bold, links as their text, code marks dropped.
         */
        fun notesText(markdown: String): CharSequence {
            val heading = Regex("^#{1,6}\\s+")
            val item = Regex("^(\\s*)[-*+]\\s+")
            val link = Regex("\\[([^\\]]*)]\\([^)]*\\)")
            val text = SpannableStringBuilder()
            val lines = markdown.replace("\r\n", "\n").trim().lines()
            lines.forEachIndexed { index, raw ->
                var line = raw.trimEnd()
                var bold = false
                heading.find(line)?.let {
                    line = line.substring(it.range.last + 1)
                    bold = true
                }
                item.find(line)?.let {
                    line = "    ".repeat(it.groupValues[1].length / 2) + "•  " +
                        line.substring(it.range.last + 1)
                }
                line = line.replace(link, "$1").replace("`", "")
                val start = text.length
                line.split("**").forEachIndexed { part, piece ->
                    val from = text.length
                    text.append(piece)
                    if (part % 2 == 1) {
                        text.setSpan(
                            StyleSpan(Typeface.BOLD),
                            from,
                            text.length,
                            Spanned.SPAN_EXCLUSIVE_EXCLUSIVE
                        )
                    }
                }
                if (bold) {
                    text.setSpan(
                        StyleSpan(Typeface.BOLD),
                        start,
                        text.length,
                        Spanned.SPAN_EXCLUSIVE_EXCLUSIVE
                    )
                }
                if (index < lines.lastIndex) {
                    text.append('\n')
                }
            }
            return text
        }
    }
}
