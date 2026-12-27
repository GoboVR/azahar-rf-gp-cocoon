// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

package org.citra.citra_emu.utils

import android.content.Intent
import android.net.Uri
import android.os.Bundle
import android.widget.Toast
import androidx.fragment.app.FragmentActivity
import androidx.lifecycle.ViewModelProvider
import org.citra.citra_emu.fragments.CitraDirectoryDialogFragment
import org.citra.citra_emu.fragments.CopyDirProgressDialogFragment
import org.citra.citra_emu.viewmodel.HomeViewModel

/**
 * Citra directory initialization ui flow controller.
 */
class CitraDirectoryHelper(
    private val fragmentActivity: FragmentActivity,
    private val lostPermission: Boolean
) {
    private val model get() = ViewModelProvider(fragmentActivity)[HomeViewModel::class.java]

    fun showCitraDirectoryDialog(result: Uri) {
        if (CiaQueue.directoryLock.readLockCount > 0) {
            if (lostPermission) model.setPickingUserDir(false)
            Toast.makeText(fragmentActivity, fragmentActivity.ciaText(
                "请先退出游戏并等待安装结束后再更换用户目录", "Close games and wait for installation before changing directories."
            ), Toast.LENGTH_LONG).show()
            return
        }
        CitraDirectoryDialogFragment.newInstance(result, lostPermission)
            .show(fragmentActivity.supportFragmentManager, CitraDirectoryDialogFragment.TAG)
    }

    fun confirmDirectory(path: Uri, moveData: Boolean) {
        val previous = PermissionsHandler.citraDirectory
        if (path == previous && !lostPermission) return
        val flags = Intent.FLAG_GRANT_WRITE_URI_PERMISSION or Intent.FLAG_GRANT_READ_URI_PERMISSION
        try {
            fragmentActivity.contentResolver.takePersistableUriPermission(path, flags)
            val manager = fragmentActivity.supportFragmentManager
            if (moveData && previous.toString().isNotEmpty()) {
                if (model.startCopy(previous, path)) {
                    CopyDirProgressDialogFragment().show(manager, CopyDirProgressDialogFragment.TAG)
                }
                return
            }
            if (initializeCitraDirectory(path)) {
                model.setUserDir(fragmentActivity, path.path.orEmpty())
                model.setPickingUserDir(false)
                manager.setFragmentResult(DIRECTORY_SELECTED, Bundle.EMPTY)
                return
            }
        } catch (e: SecurityException) {
            Log.error("[Directory] Access denied: ${e.message}")
        }
        if (lostPermission) model.setPickingUserDir(false)
        Toast.makeText(fragmentActivity, fragmentActivity.ciaText(
            "未切换目录，请检查权限并等待安装结束。",
            "Directory not changed. Check access and wait for installation."
        ), Toast.LENGTH_LONG).show()
    }

    companion object {
        const val DIRECTORY_SELECTED = "citraDirectorySelected"

        fun initializeCitraDirectory(path: Uri): Boolean = CiaQueue.exclusive {
            val previous = PermissionsHandler.citraDirectory
            fun activate(directory: Uri): Boolean {
                PermissionsHandler.setCitraDirectory(directory.toString())
                DirectoryInitialization.resetCitraDirectoryState()
                return try {
                    DirectoryInitialization.start()
                    DirectoryInitialization.areCitraDirectoriesReady()
                } catch (e: Exception) {
                    Log.error("[Directory] Initialization failed: ${e.message}")
                    false
                }
            }
            val changed = activate(path)
            if (!changed) activate(previous)
            changed
        }
    }
}
