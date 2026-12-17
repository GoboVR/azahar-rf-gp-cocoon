// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

package org.citra.citra_emu.utils

import android.app.Activity
import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.os.Handler
import android.os.Looper
import android.view.PixelCopy
import android.view.SurfaceView
import java.io.File
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.citra.citra_emu.R

/** Best-effort, local only. A backup retains the original state token even when its slot changes. */
object StatePreviews {
    @OptIn(kotlinx.coroutines.ExperimentalCoroutinesApi::class)
    private val io = Dispatchers.IO.limitedParallelism(1)
    private val scope = CoroutineScope(SupervisorJob() + io)
    private fun file(context: Context, title: Long, token: Long) =
        File(context.cacheDir, "gp-state-previews/$title-$token.jpg")

    fun capture(activity: Activity, title: Long, token: Long) {
        val surface = activity.findViewById<SurfaceView>(R.id.surface_emulation) ?: return
        val frame = surface.holder.surfaceFrame
        if (!surface.holder.surface.isValid || frame.isEmpty || token <= 1L) return
        val scale = 240f / maxOf(frame.width(), frame.height())
        val context = activity.applicationContext
        try {
            val image = Bitmap.createBitmap(
                (frame.width() * scale).toInt().coerceAtLeast(1),
                (frame.height() * scale).toInt().coerceAtLeast(1), Bitmap.Config.ARGB_8888
            )
            PixelCopy.request(surface, image, { result ->
                if (result == PixelCopy.SUCCESS) scope.launch {
                    try {
                        val target = file(context, title, token)
                        val dir = target.parentFile ?: return@launch
                        dir.mkdirs()
                        val temp = File(dir, "preview.tmp")
                        if (temp.outputStream().use { image.compress(Bitmap.CompressFormat.JPEG, 85, it) }) {
                            temp.renameTo(target)
                        }
                        dir.listFiles { f -> f.extension == "jpg" }?.sortedByDescending { it.lastModified() }
                            ?.drop(256)?.forEach { it.delete() }
                    } catch (_: Exception) {
                        // A full cache must never change the outcome of a save.
                    } catch (_: OutOfMemoryError) {
                        // Low-memory devices can still keep the state without an image.
                    } finally {
                        image.recycle()
                    }
                } else image.recycle()
            }, Handler(Looper.getMainLooper()))
        } catch (_: RuntimeException) {
            // The surface can disappear during a rotation or game exit.
        } catch (_: OutOfMemoryError) {
            // Previews are optional on memory-constrained devices.
        }
    }

    suspend fun load(context: Context, title: Long, token: Long): Bitmap? = withContext(io) {
        try {
            val source = file(context, title, token)
            if (source.isFile) BitmapFactory.decodeFile(source.path) else null
        } catch (_: Exception) {
            null
        } catch (_: OutOfMemoryError) {
            null
        }
    }
}
