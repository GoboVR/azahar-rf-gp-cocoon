// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

package org.citra.citra_emu.viewmodel

import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.launch
import org.citra.citra_emu.NativeLibrary
import org.citra.citra_emu.display.QuickGraphics
import org.citra.citra_emu.features.settings.model.CitraSettings
import org.citra.citra_emu.utils.EmulationSession

class EmulationViewModel : ViewModel() {
    internal var session: EmulationSession? = null

    internal data class GraphicsSession(
        val gameId: String? = CitraSettings.activeSettings.gameId,
        val title: Long = NativeLibrary.getRunningTitleId(),
        val generation: Long = NativeLibrary.getStateGeneration()
    ) {
        fun current() = gameId == CitraSettings.activeSettings.gameId &&
            title == NativeLibrary.getRunningTitleId() && generation == NativeLibrary.getStateGeneration()
    }

    internal data class GraphicsSave(val session: GraphicsSession, val success: Boolean? = null)
    private val _graphicsSave = MutableStateFlow<GraphicsSave?>(null)
    internal val graphicsSave = _graphicsSave.asStateFlow()

    internal fun saveGraphics(session: GraphicsSession, current: QuickGraphics, original: QuickGraphics): Boolean {
        if (_graphicsSave.value != null || !session.current()) return false
        _graphicsSave.value = GraphicsSave(session)
        viewModelScope.launch {
            val success = current.save(CitraSettings.activeSettings, original)
            _graphicsSave.value = GraphicsSave(session, success)
        }
        return true
    }

    internal fun consumeGraphicsSave(result: GraphicsSave) {
        _graphicsSave.compareAndSet(result, null)
    }

    private val _emulationStarted = MutableStateFlow(false)
    val emulationStarted = _emulationStarted.asStateFlow()

    // The count, limit and label belong to the same native callback.
    data class ShaderProgress(val message: String, val current: Int, val total: Int)

    private val _shaderProgress = MutableStateFlow(ShaderProgress("", 0, 0))
    val shaderProgress = _shaderProgress.asStateFlow()

    fun updateProgress(msg: String, progress: Int, max: Int) {
        _shaderProgress.value = ShaderProgress(msg, progress, max)
    }

    fun setEmulationStarted(started: Boolean) {
        _emulationStarted.value = started
    }
}
