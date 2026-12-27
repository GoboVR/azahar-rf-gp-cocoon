// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

package org.citra.citra_emu.viewmodel

import android.net.Uri
import androidx.fragment.app.FragmentActivity
import androidx.lifecycle.LiveData
import androidx.lifecycle.MutableLiveData
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.preference.PreferenceManager
import java.io.File
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.citra.citra_emu.CitraApplication
import org.citra.citra_emu.NativeLibrary
import org.citra.citra_emu.R
import org.citra.citra_emu.features.settings.model.CitraSettings
import org.citra.citra_emu.features.settings.utils.SettingsFile
import org.citra.citra_emu.utils.CiaQueue
import org.citra.citra_emu.utils.CitraDirectoryHelper
import org.citra.citra_emu.utils.FileUtil
import org.citra.citra_emu.utils.GameFolders
import org.citra.citra_emu.utils.Log
import org.citra.citra_emu.utils.PermissionsHandler

class HomeViewModel : ViewModel() {
    val navigationVisible get() = _navigationVisible.asStateFlow()
    private val _navigationVisible = MutableStateFlow(Pair(false, false))

    val statusBarShadeVisible get() = _statusBarShadeVisible.asStateFlow()
    private val _statusBarShadeVisible = MutableStateFlow(true)

    val isPickingUserDir get() = _isPickingUserDir.asStateFlow()
    private val _isPickingUserDir = MutableStateFlow(false)

    val userDir get() = _userDir.asStateFlow()
    private val _userDir = MutableStateFlow(
        Uri.parse(
            PreferenceManager.getDefaultSharedPreferences(CitraApplication.appContext)
                .getString(PermissionsHandler.CITRA_DIRECTORY, "")
        ).path ?: ""
    )

    val gamesDir get() = _gamesDir.asStateFlow()
    private val _gamesDir = MutableStateFlow(GameFolders.summary)

    enum class CopyState { IDLE, COPYING, SUCCESS, FAILED }
    data class CopyProgress(val message: String = "", val count: Int = 0, val total: Int = 0)

    private val _copyState = MutableStateFlow(CopyState.IDLE)
    val copyState = _copyState.asStateFlow()
    private val _copyProgress = MutableStateFlow(CopyProgress())
    val copyProgress = _copyProgress.asStateFlow()

    var navigatedToSetup = false

    var setupCurrentPage = 0

    private val _selectedCitraDirectory = MutableLiveData<Uri?>()
    val selectedCitraDirectoryLiveData: LiveData<Uri?> = _selectedCitraDirectory
    var selectedCitraDirectory: Uri?
        get() = _selectedCitraDirectory.value
        set(value) {
            _selectedCitraDirectory.value = value
        }

    private val _selectedGamesDirectory = MutableLiveData<Uri?>()
    val selectedGamesDirectoryLiveData: LiveData<Uri?> = _selectedGamesDirectory
    var selectedGamesDirectory: Uri?
        get() = _selectedGamesDirectory.value
        set(value) {
            _selectedGamesDirectory.value = value
        }

    var updatePromptShown = false

    fun setNavigationVisibility(visible: Boolean, animated: Boolean) {
        if (_navigationVisible.value.first == visible) {
            return
        }
        _navigationVisible.value = Pair(visible, animated)
    }

    fun setStatusBarShadeVisibility(visible: Boolean) {
        if (_statusBarShadeVisible.value == visible) {
            return
        }
        _statusBarShadeVisible.value = visible
    }

    fun setPickingUserDir(picking: Boolean) {
        _isPickingUserDir.value = picking
    }

    fun setUserDir(activity: FragmentActivity, dir: String) {
        // A new root can omit entries that were set in the previous one.
        val settings = CitraSettings.activeSettings
        settings.gameId = null
        settings.clearAll()
        SettingsFile.loadGlobalSettings(settings)
        ViewModelProvider(activity)[GamesViewModel::class.java].reloadGames(true)
        _userDir.value = dir
    }

    fun onGameFoldersChanged(activity: FragmentActivity) {
        ViewModelProvider(activity)[GamesViewModel::class.java].reloadGames(true)
        _gamesDir.value = GameFolders.summary
    }

    // Keep the operation and its terminal state across Activity recreation.
    fun startCopy(previous: Uri, path: Uri): Boolean {
        if (_copyState.value != CopyState.IDLE) return false
        _copyProgress.value = CopyProgress()
        _copyState.value = CopyState.COPYING
        viewModelScope.launch {
            val copied = try {
                withContext(Dispatchers.IO) { copyAndActivate(previous, path) }
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Log.error("[Directory] Migration failed: ${e.message}")
                false
            }
            setPickingUserDir(false)
            _copyState.value = if (copied) CopyState.SUCCESS else CopyState.FAILED
        }
        return true
    }

    fun consumeCopyResult() {
        if (_copyState.value != CopyState.COPYING) _copyState.value = CopyState.IDLE
    }

    private fun copyAndActivate(previous: Uri, path: Uri) = CiaQueue.exclusive {
        val context = CitraApplication.appContext
        val destination = CiaQueue.journal(context, path)
        if (listOf(".stage", ".swap", ".done").any { File(destination + it).exists() } ||
            previous != PermissionsHandler.citraDirectory ||
            !NativeLibrary.recoverCia(CiaQueue.journal(context))
        ) return@exclusive false

        var activated = false
        FileUtil.copyDir(previous.toString(), path.toString(), object : FileUtil.CopyDirListener {
            override fun onSearchProgress(directoryName: String) {
                _copyProgress.value = CopyProgress(context.getString(R.string.searching_directory, directoryName))
            }

            override fun onCopyProgress(filename: String, progress: Int, max: Int) {
                _copyProgress.value = CopyProgress(context.getString(R.string.copy_file_name, filename), progress, max)
            }

            override fun onComplete() {
                activated = CitraDirectoryHelper.initializeCitraDirectory(path)
            }
        })
        activated
    }
}
