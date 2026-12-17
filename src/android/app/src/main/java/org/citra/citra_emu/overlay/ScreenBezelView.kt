// Licensed under GPLv3 or any later version
package org.citra.citra_emu.overlay

import android.content.Context
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Paint
import android.graphics.Rect
import android.os.Handler
import android.os.Looper
import android.util.AttributeSet
import androidx.appcompat.widget.AppCompatImageView
import java.lang.ref.WeakReference

/** One set of textures for both windows. Recompute cutouts only on layout or view changes. */
class ScreenBezelView @JvmOverloads constructor(
    context: Context, attrs: AttributeSet? = null, private val secondary: Boolean = false
) : AppCompatImageView(context, attrs) {
    companion object {
        private val main = Handler(Looper.getMainLooper())
        private val views = Array(2) { WeakReference<ScreenBezelView>(null) }
        private val layouts = Array(2) { IntArray(14) }
        private var images: Pair<Bitmap?, Bitmap?>? = null
        private var opacity = 1f

        fun layoutChanged(secondary: Boolean, windows: IntArray) {
            val index = if (secondary) 1 else 0
            main.post {
                layouts[index] = windows
                views[index].get()?.updateRegions()
            }
        }

        internal fun display(pair: Pair<Bitmap?, Bitmap?>?, alpha: Float) {
            images = pair
            opacity = alpha
            views.forEach { it.get()?.sync() }
        }
    }

    private val index = if (secondary) 1 else 0
    private val holes = Array(3) { Rect() }
    private val zones = Array(2) { Rect() }
    private val paint = Paint(Paint.FILTER_BITMAP_FLAG)

    override fun onAttachedToWindow() {
        super.onAttachedToWindow()
        views[index] = WeakReference(this)
        sync()
    }

    override fun onDetachedFromWindow() {
        if (views[index].get() === this) views[index].clear()
        super.onDetachedFromWindow()
    }

    private fun sync() {
        if (secondary) visibility = if (images == null) GONE else VISIBLE
        if (images != null) alpha = opacity
        updateRegions()
        parent?.requestTransparentRegion(this)
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        updateRegions()
    }

    private fun updateRegions() {
        if (images != null) {
            val regions = BezelFiles.regions(layouts[index], width, height)
            (holes + zones).forEachIndexed { i, rect ->
                val p = i * 4
                rect.set(regions[p], regions[p + 1], regions[p + 2], regions[p + 3])
            }
        }
        invalidate()
    }

    override fun onDraw(canvas: Canvas) {
        val pair = images ?: return super.onDraw(canvas)
        val save = canvas.save()
        for (hole in holes) if (!hole.isEmpty) canvas.clipOutRect(hole)
        if (!zones[0].isEmpty) pair.first?.let { canvas.drawBitmap(it, null, zones[0], paint) }
        if (!zones[1].isEmpty) pair.second?.let { canvas.drawBitmap(it, null, zones[1], paint) }
        canvas.restoreToCount(save)
    }
}
