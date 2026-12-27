// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

package org.citra.citra_emu.fragments

import android.app.Dialog
import android.os.Bundle
import android.view.LayoutInflater
import android.view.View
import android.view.ViewGroup
import android.widget.Toast
import androidx.fragment.app.DialogFragment
import androidx.fragment.app.activityViewModels
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.lifecycleScope
import androidx.lifecycle.repeatOnLifecycle
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.launch
import org.citra.citra_emu.R
import org.citra.citra_emu.databinding.DialogCopyDirBinding
import org.citra.citra_emu.utils.CitraDirectoryHelper
import org.citra.citra_emu.utils.ciaText
import org.citra.citra_emu.utils.PermissionsHandler
import org.citra.citra_emu.viewmodel.HomeViewModel
import org.citra.citra_emu.viewmodel.HomeViewModel.CopyState

class CopyDirProgressDialogFragment : DialogFragment() {
    private var _binding: DialogCopyDirBinding? = null
    private val binding get() = _binding!!

    private val homeViewModel: HomeViewModel by activityViewModels()

    override fun onCreateDialog(savedInstanceState: Bundle?): Dialog {
        _binding = DialogCopyDirBinding.inflate(layoutInflater)

        isCancelable = false
        return MaterialAlertDialogBuilder(requireContext())
            .setView(binding.root)
            .setTitle(R.string.moving_data)
            .create()
    }

    override fun onCreateView(
        inflater: LayoutInflater,
        container: ViewGroup?,
        savedInstanceState: Bundle?
    ): View = binding.root

    override fun onViewCreated(view: View, savedInstanceState: Bundle?) {
        super.onViewCreated(view, savedInstanceState)

        viewLifecycleOwner.lifecycleScope.launch {
            viewLifecycleOwner.repeatOnLifecycle(Lifecycle.State.STARTED) {
                launch {
                    homeViewModel.copyProgress.collect {
                        binding.messageText.text = it.message
                        binding.progressBar.max = it.total
                        binding.progressBar.progress = it.count
                    }
                }
                val state = homeViewModel.copyState.first { it != CopyState.COPYING }
                when (state) {
                    CopyState.SUCCESS -> {
                        homeViewModel.setUserDir(requireActivity(), PermissionsHandler.citraDirectory.path.orEmpty())
                        parentFragmentManager.setFragmentResult(CitraDirectoryHelper.DIRECTORY_SELECTED, Bundle.EMPTY)
                        Toast.makeText(requireContext(), R.string.copy_complete, Toast.LENGTH_SHORT).show()
                    }
                    CopyState.FAILED -> Toast.makeText(requireContext(), requireContext().ciaText(
                        "迁移未完成，已保留原目录。请检查安装状态、权限和剩余空间。",
                        "Migration incomplete. Original directory kept. Check installs, access and free space."
                    ), Toast.LENGTH_LONG).show()
                    // A restored dialog after process death has no in-flight copy.
                    CopyState.IDLE, CopyState.COPYING -> Unit
                }
                dismiss()
                homeViewModel.consumeCopyResult()
            }
        }
    }

    override fun onDestroyView() {
        super.onDestroyView()
        _binding = null
    }

    companion object {
        const val TAG = "CopyDirProgressDialog"
    }
}
