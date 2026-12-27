// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

package org.citra.citra_emu.utils

import android.os.Handler
import android.os.Looper
import androidx.annotation.Keep
import org.citra.citra_emu.NativeLibrary
import org.citra.citra_emu.R

@Keep
object DiskShaderCacheProgress {
    private val main = Handler(Looper.getMainLooper())

    @JvmStatic
    fun loadProgress(launch: Long, stage: LoadCallbackStage, progress: Int, max: Int, obj: String) {
        if (!EmulationSession.accepts(launch)) return
        main.post {
            if (!EmulationSession.accepts(launch)) return@post
            if (stage == LoadCallbackStage.Complete) {
                EmulationSession.markReady(launch)?.let { NativeLibrary.deliverSessionEvents(it) }
                return@post
            }
            val emulationActivity = NativeLibrary.sEmulationActivity.get() ?: return@post
            if (emulationActivity.isDestroyed || emulationActivity.isFinishing) return@post
            val emulationViewModel = emulationActivity.emulationViewModel
            val owner = emulationViewModel.session ?: return@post
            if (owner.id != launch || owner.ended) return@post
            when (stage) {
                LoadCallbackStage.Prepare -> emulationViewModel.updateProgress("", 0, 0)

                LoadCallbackStage.Decompile -> {
                    emulationViewModel.updateProgress(
                        emulationActivity.getString(R.string.preparing_shaders),
                        progress,
                        max
                    )
                }

                LoadCallbackStage.Build -> {
                    emulationViewModel.updateProgress(
                        emulationActivity.getString(R.string.building_shaders, obj),
                        progress,
                        max
                    )
                }

                LoadCallbackStage.Complete -> Unit
            }
        }
    }

    // Equivalent to VideoCore::LoadCallbackStage
    enum class LoadCallbackStage {
        Prepare,
        Decompile,
        Build,
        Complete
    }
}
