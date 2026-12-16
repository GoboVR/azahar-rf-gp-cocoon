// Copyright 2023 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

package org.citra.citra_emu.viewmodel

import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

class TaskViewModel : ViewModel() {
    val result: StateFlow<Any> get() = _result
    private val _result = MutableStateFlow(Any())

    val isComplete: StateFlow<Boolean> get() = _isComplete
    private val _isComplete = MutableStateFlow(false)

    val isRunning: StateFlow<Boolean> get() = _isRunning
    private val _isRunning = MutableStateFlow(false)

    val cancelled: StateFlow<Boolean> get() = _cancelled
    private val _cancelled = MutableStateFlow(false)

    fun setCancelled(value: Boolean) {
        _cancelled.value = value
    }

    fun runTask(work: (suspend () -> Any)?, interrupted: String) {
        if (isRunning.value || isComplete.value) return
        // Rotation keeps the ViewModel. Process restoration keeps only the dialog arguments.
        if (work == null) {
            _result.value = interrupted
            _isComplete.value = true
            return
        }
        _isRunning.value = true
        viewModelScope.launch {
            _result.value = withContext(Dispatchers.IO) { work() }
            _isRunning.value = false
            _isComplete.value = true
        }
    }
}

enum class TaskState {
    Completed,
    Failed,
    Cancelled
}
