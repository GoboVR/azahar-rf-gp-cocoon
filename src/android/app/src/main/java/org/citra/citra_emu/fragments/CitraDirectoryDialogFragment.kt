// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

package org.citra.citra_emu.fragments

import android.app.Dialog
import android.content.DialogInterface
import android.net.Uri
import android.os.Bundle
import android.view.View
import androidx.fragment.app.DialogFragment
import androidx.lifecycle.ViewModelProvider
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import org.citra.citra_emu.R
import org.citra.citra_emu.databinding.DialogCitraDirectoryBinding
import org.citra.citra_emu.ui.main.MainActivity
import org.citra.citra_emu.utils.BuildUtil
import org.citra.citra_emu.utils.CitraDirectoryHelper
import org.citra.citra_emu.utils.PermissionsHandler
import org.citra.citra_emu.utils.ciaText
import org.citra.citra_emu.viewmodel.HomeViewModel

class CitraDirectoryDialogFragment : DialogFragment() {
    private lateinit var binding: DialogCitraDirectoryBinding

    override fun onCreateDialog(savedInstanceState: Bundle?): Dialog {
        binding = DialogCitraDirectoryBinding.inflate(layoutInflater)

        val path = Uri.parse(requireArguments().getString(PATH))

        binding.checkBox.isChecked = savedInstanceState?.getBoolean(MOVE_DATE_ENABLE) ?: false
        val oldPath = PermissionsHandler.citraDirectory
        if (requireArguments().getBoolean(LOST_PERMISSION) ||
            !PermissionsHandler.hasWriteAccess(requireActivity()) ||
            oldPath.toString() == path.toString()
        ) {
            binding.checkBox.visibility = View.GONE
        }
        binding.path.text = path.path
        binding.path.isSelected = true

        isCancelable = false
        return MaterialAlertDialogBuilder(requireContext())
            .apply {
                if (!BuildUtil.isGooglePlayBuild) {
                    val folder = if (BuildUtil.isGpStandalone) "Azahar-GP-Solo" else "Azahar-GP"
                    val example = if (BuildUtil.isGpRc) "$folder-RC" else folder
                    setMessage(requireContext().ciaText(
                        "可使用独立目录（如 $example）。Solo 和独立 RC 首次继承已有设置，之后分开保存。共用目录会共享游戏存档、即时档和系统资料，请勿同时写入。",
                        "You can use a separate folder such as $example. Solo and standalone RC builds copy settings once. Saves, save states and system data remain shared. Avoid simultaneous writes."
                    ))
                }
            }
            .setView(binding.root)
            .setTitle(R.string.select_citra_user_folder)
            .setPositiveButton(android.R.string.ok) { _: DialogInterface?, _: Int ->
                val move = binding.checkBox.visibility != View.GONE && binding.checkBox.isChecked
                CitraDirectoryHelper(requireActivity(), requireArguments().getBoolean(LOST_PERMISSION))
                    .confirmDirectory(path, move)
            }
            .setNegativeButton(android.R.string.cancel) { _: DialogInterface?, _: Int ->
                if (requireArguments().getBoolean(LOST_PERMISSION)) {
                    ViewModelProvider(requireActivity())[HomeViewModel::class.java].setPickingUserDir(false)
                } else if (!PermissionsHandler.hasWriteAccess(requireContext())) {
                    PermissionsHandler.compatibleSelectDirectory(
                        (requireActivity() as MainActivity).openCitraDirectory
                    )
                }
            }
            .show()
    }

    override fun onSaveInstanceState(outState: Bundle) {
        super.onSaveInstanceState(outState)
        outState.putBoolean(MOVE_DATE_ENABLE, binding.checkBox.isChecked)
    }

    companion object {
        const val TAG = "citra_directory_dialog_fragment"
        private const val MOVE_DATE_ENABLE = "IS_MODE_DATA_ENABLE"
        private const val PATH = "path"

        private const val LOST_PERMISSION = "lostPermission"

        fun newInstance(path: Uri, lostPermission: Boolean) = CitraDirectoryDialogFragment().apply {
            arguments = Bundle().apply {
                putString(PATH, path.toString())
                putBoolean(LOST_PERMISSION, lostPermission)
            }
        }
    }
}
