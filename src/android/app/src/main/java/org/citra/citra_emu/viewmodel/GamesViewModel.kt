// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

package org.citra.citra_emu.viewmodel

import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import java.util.Locale
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.citra.citra_emu.model.Game
import org.citra.citra_emu.utils.GameHelper
import org.citra.citra_emu.utils.GameMetadataCache

class GamesViewModel : ViewModel() {
    val games get() = _games.asStateFlow()
    private val _games = MutableStateFlow(emptyList<Game>())

    val searchedGames get() = _searchedGames.asStateFlow()
    private val _searchedGames = MutableStateFlow(emptyList<Game>())

    val isReloading get() = _isReloading.asStateFlow()
    private val _isReloading = MutableStateFlow(false)

    val shouldSwapData get() = _shouldSwapData.asStateFlow()
    private val _shouldSwapData = MutableStateFlow(false)

    val shouldScrollToTop get() = _shouldScrollToTop.asStateFlow()
    private val _shouldScrollToTop = MutableStateFlow(false)

    val searchFocused get() = _searchFocused.asStateFlow()
    private val _searchFocused = MutableStateFlow(false)

    init {
        _isReloading.value = true
        viewModelScope.launch {
            runReloadLoop(directoryChanged = false, loadCache = true)
        }
    }

    private fun setGames(games: List<Game>) {
        GameHelper.cachedGameList = games
        val locale = Locale.getDefault()
        val visible = games.filterTo(ArrayList(games.size)) {
            !it.isSystemTitle || it.isVisibleSystemTitle
        }
        visible.sortWith(compareBy({ it.title.lowercase(locale) }, { it.path }))
        _games.value = visible
    }

    fun setSearchedGames(games: List<Game>) {
        _searchedGames.value = games
    }

    fun setShouldSwapData(shouldSwap: Boolean) {
        _shouldSwapData.value = shouldSwap
    }

    fun setShouldScrollToTop(shouldScroll: Boolean) {
        _shouldScrollToTop.value = shouldScroll
    }

    fun setSearchFocused(searchFocused: Boolean) {
        _searchFocused.value = searchFocused
    }

    // Null means no pending scan. A regular refresh must not clear a directory change.
    private var pendingReload: Boolean? = null

    fun reloadGames(directoryChanged: Boolean) {
        if (isReloading.value) {
            pendingReload = directoryChanged || pendingReload == true
            return
        }
        _isReloading.value = true

        viewModelScope.launch {
            runReloadLoop(directoryChanged)
        }
    }

    private suspend fun runReloadLoop(directoryChanged: Boolean, loadCache: Boolean = false) {
        var swapData = directoryChanged
        var preload = loadCache
        try {
            do {
                pendingReload = null
                withContext(Dispatchers.IO) {
                    val cached = if (preload) GameMetadataCache.loadInitialGames() else emptyList()
                    if (cached.isNotEmpty()) setGames(cached)
                    val scanned = GameHelper.getGames()
                    // Cache hits reuse the same instances. Avoid sorting the same snapshot twice.
                    if (cached.isEmpty() || scanned.size != cached.size ||
                        scanned.indices.any { scanned[it] !== cached[it] }
                    ) {
                        setGames(scanned)
                    }
                }
                preload = false
                swapData = swapData || pendingReload == true
            } while (pendingReload != null)
        } finally {
            _isReloading.value = false
        }

        if (swapData) {
            setShouldSwapData(true)
        }
    }
}
