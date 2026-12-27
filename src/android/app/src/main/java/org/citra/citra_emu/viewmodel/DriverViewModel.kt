// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

package org.citra.citra_emu.viewmodel

import android.net.Uri
import android.widget.Toast
import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.citra.citra_emu.CitraApplication
import org.citra.citra_emu.R
import org.citra.citra_emu.utils.DriverChanges
import org.citra.citra_emu.utils.DriverSwitchGate
import org.citra.citra_emu.utils.FileUtil.asDocumentFile
import org.citra.citra_emu.utils.GpuDriverHelper
import org.citra.citra_emu.utils.GpuDriverMetadata

class DriverViewModel : ViewModel() {
    val areDriversLoading get() = _areDriversLoading.asStateFlow()
    private val _areDriversLoading = MutableStateFlow(false)

    val isDriverReady get() = _isDriverReady.asStateFlow()
    private val _isDriverReady = MutableStateFlow(true)

    val isDeletingDrivers get() = _isDeletingDrivers.asStateFlow()
    private val _isDeletingDrivers = MutableStateFlow(false)

    val driverList get() = _driverList.asStateFlow()
    private val _driverList = MutableStateFlow(emptyList<Pair<Uri, GpuDriverMetadata>>())

    var selectedDriver = -1

    private val _selectedDriverMetadata = MutableStateFlow(GpuDriverHelper.currentDriverLabel)
    private var selectionChanged = false
    val selectedDriverMetadata: StateFlow<String> get() = _selectedDriverMetadata

    private val driversToDelete = mutableListOf<Pair<Uri, GpuDriverMetadata>>()

    val isInteractionAllowed
        get() = !areDriversLoading.value && isDriverReady.value && !isDeletingDrivers.value

    init {
        _areDriversLoading.value = true
        viewModelScope.launch {
            try {
                val drivers = withContext(Dispatchers.IO) { GpuDriverHelper.getDrivers() }
                _driverList.value = drivers
                updateSelection()
            } finally {
                _areDriversLoading.value = false
            }
        }
    }

    fun chooseDriver(index: Int) {
        if (!isInteractionAllowed || index !in driverList.value.indices) return
        selectionChanged = true
        setSelectedDriverIndex(index)
    }

    fun setSelectedDriverIndex(value: Int) {
        selectedDriver = value
    }

    // Reimporting a pending deletion restores the original managed file. Do this
    // before copying so even a provider that cannot delete a duplicate is safe.
    fun pendingDriver(metadata: GpuDriverMetadata) =
        driversToDelete.firstOrNull { it.second == metadata }

    fun restorePendingDriver(item: Pair<Uri, GpuDriverMetadata>): Boolean {
        if (!isInteractionAllowed || !driversToDelete.remove(item)) return false
        addDriver(item)
        return true
    }

    fun addDriver(driverData: Pair<Uri, GpuDriverMetadata>) {
        val driverIndex = _driverList.value.indexOfFirst { it == driverData }
        if (driverIndex == -1) {
            setSelectedDriverIndex(_driverList.value.size)
            selectionChanged = true
            _driverList.value = _driverList.value + driverData
        } else {
            chooseDriver(driverIndex)
        }
    }

    fun removeDriver(driverData: Pair<Uri, GpuDriverMetadata>) {
        driversToDelete.add(driverData)
        _driverList.value = _driverList.value - driverData
    }

    fun retryInstalledDriver() {
        if (!isInteractionAllowed || !GpuDriverHelper.canRetryInstalled) return
        if (selectionChanged || driversToDelete.isNotEmpty()) {
            Toast.makeText(CitraApplication.appContext, R.string.gp_driver_pending_changes,
                Toast.LENGTH_LONG).show()
            return
        }
        applyChanges(retryInstalled = true)
    }

    fun onCloseDriverManager() {
        if (isInteractionAllowed) applyChanges(retryInstalled = false)
    }

    private fun applyChanges(retryInstalled: Boolean) {
        val deleting = driversToDelete.toList()
        driversToDelete.clear()
        val driver = driverList.value.getOrNull(selectedDriver)
        val change = retryInstalled || selectionChanged && driver != null &&
            (!GpuDriverHelper.isCurrentDriver(driver) || GpuDriverHelper.needsSourceRecord(driver) ||
                GpuDriverHelper.isFallback)
        selectionChanged = false
        if (!change && deleting.isEmpty()) return
        _isDeletingDrivers.value = deleting.isNotEmpty()
        _isDriverReady.value = !change
        val switching = if (change) DriverSwitchGate.begin() else null
        val job = viewModelScope.launch {
            try {
                val result = withContext(Dispatchers.IO) {
                    DriverChanges.apply(deleting, activate = {
                        try {
                            when {
                                retryInstalled -> GpuDriverHelper.retryInstalled()
                                !change -> true
                                else -> activateDriver(checkNotNull(driver), deleting.isNotEmpty())
                            }
                        } finally {
                            // The loader has been published. Don't delay launch for SAF cleanup.
                            switching?.close()
                        }
                    }) { item ->
                        !GpuDriverHelper.isCurrentDriver(item) &&
                            item.first.asDocumentFile()?.delete() == true
                    }
                }
                if (deleting.isNotEmpty()) {
                    val stored = withContext(Dispatchers.IO) { GpuDriverHelper.getDrivers() }
                    // A provider may return an incomplete listing after a permission or I/O
                    // failure. Keep untouched rows and restore failed removals by URI.
                    val removed = (deleting - result.retained.toSet()).map { it.first }.toSet()
                    _driverList.value = (stored + _driverList.value + result.retained)
                        .filterNot { it.first in removed }
                        .distinctBy { it.first }
                }
                if (!result.applied) {
                    showDriverFailure()
                } else if (result.retained.isNotEmpty()) {
                    Toast.makeText(
                        CitraApplication.appContext,
                        R.string.gp_driver_delete_failed,
                        Toast.LENGTH_LONG
                    ).show()
                }
            } finally {
                updateSelection()
                _isDeletingDrivers.value = false
                _isDriverReady.value = true
            }
        }
        // Also release a switch cancelled before its coroutine ever starts.
        switching?.let { gate -> job.invokeOnCompletion { gate.close() } }
    }

    private fun activateDriver(driver: Pair<Uri, GpuDriverMetadata>, deleting: Boolean): Boolean {
        when (driver.first) {
            GpuDriverHelper.SYSTEM_DRIVER -> {
                if (deleting && GpuDriverHelper.builtInDriverData == null) {
                    GpuDriverHelper.installDefaultDriver()
                } else {
                    GpuDriverHelper.installSystemDriver()
                }
            }
            GpuDriverHelper.BUILT_IN_DRIVER -> GpuDriverHelper.installBuiltInDriver()
            else -> if (!GpuDriverHelper.installCustomDriverPartial(driver.first)) return false
        }
        return GpuDriverHelper.isCurrentDriver(driver)
    }

    private fun showDriverFailure() {
        val context = CitraApplication.appContext
        Toast.makeText(
            context,
            context.getString(R.string.gp_driver_not_applied, GpuDriverHelper.currentDriverLabel),
            Toast.LENGTH_LONG
        ).show()
    }

    private fun updateSelection() {
        _selectedDriverMetadata.value = GpuDriverHelper.currentDriverLabel
        val drivers = driverList.value
        setSelectedDriverIndex(drivers.indices.singleOrNull {
            GpuDriverHelper.isCurrentDriver(drivers[it])
        } ?: -1)
    }
}
