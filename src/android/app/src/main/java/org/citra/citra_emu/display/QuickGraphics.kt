// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

package org.citra.citra_emu.display

import org.citra.citra_emu.NativeLibrary
import org.citra.citra_emu.features.settings.model.AbstractSetting
import org.citra.citra_emu.features.settings.model.BooleanSetting
import org.citra.citra_emu.features.settings.model.CitraSettings
import org.citra.citra_emu.features.settings.model.IntSetting
import org.citra.citra_emu.features.settings.utils.SettingsFile

/** Preview never modifies the settings model. Only explicit changes are committed. */
internal data class QuickGraphics(
    val resolution: Int,
    val upscaling: Int,
    val sharpness: Int,
    val bottom: Boolean,
    val output: Int,
    val supersampling: Boolean,
    val fps: Boolean
) {
    constructor(settings: CitraSettings) : this(
        settings.get(IntSetting.RESOLUTION_FACTOR),
        settings.get(IntSetting.SCREEN_UPSCALING),
        settings.get(IntSetting.SCREEN_UPSCALING_SHARPNESS),
        settings.get(BooleanSetting.SCREEN_UPSCALING_BOTTOM),
        settings.get(IntSetting.OUTPUT_RESOLUTION),
        settings.get(BooleanSetting.SCREEN_SUPERSAMPLING),
        settings.get(BooleanSetting.PERF_OVERLAY_ENABLE) && settings.get(BooleanSetting.PERF_OVERLAY_SHOW_FPS)
    )

    fun preview() {
        NativeLibrary.setScreenUpscaling(upscaling, sharpness, bottom, output, supersampling, resolution)
    }

    suspend fun save(settings: CitraSettings, original: QuickGraphics): Boolean {
        val changes = mutableMapOf<AbstractSetting<*>, Any>()
        fun <T : Any> change(setting: AbstractSetting<T>, before: T, after: T) {
            if (before != after) changes[setting] = after
        }
        change(IntSetting.RESOLUTION_FACTOR, original.resolution, resolution)
        change(IntSetting.SCREEN_UPSCALING, original.upscaling, upscaling)
        change(IntSetting.SCREEN_UPSCALING_SHARPNESS, original.sharpness, sharpness)
        change(BooleanSetting.SCREEN_UPSCALING_BOTTOM, original.bottom, bottom)
        change(IntSetting.OUTPUT_RESOLUTION, original.output, output)
        change(BooleanSetting.SCREEN_SUPERSAMPLING, original.supersampling, supersampling)
        if (fps != original.fps) {
            if (fps) change(BooleanSetting.PERF_OVERLAY_ENABLE, settings.get(BooleanSetting.PERF_OVERLAY_ENABLE), true)
            change(BooleanSetting.PERF_OVERLAY_SHOW_FPS, settings.get(BooleanSetting.PERF_OVERLAY_SHOW_FPS), fps)
        }
        return changes.isEmpty() || SettingsFile.saveChanges(settings, changes)
    }
}
