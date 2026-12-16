// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

package org.citra.citra_emu.viewmodel

import androidx.lifecycle.ViewModel
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import org.citra.citra_emu.utils.EmulationSession

class EmulationViewModel : ViewModel() {
    internal var session: EmulationSession? = null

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
