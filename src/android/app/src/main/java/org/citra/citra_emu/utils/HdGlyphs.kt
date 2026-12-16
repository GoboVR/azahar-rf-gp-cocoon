// Licensed under GPLv3 or any later version
package org.citra.citra_emu.utils

import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Rect
import android.graphics.Typeface
import java.nio.ByteBuffer
import java.util.Locale
import kotlin.math.min

/** A compact grid of independent alpha masks. Empty tiles keep the game's original glyph. */
object HdGlyphs {
    private const val COLUMNS = 32

    fun render(text: String, width: Int, height: Int): ByteArray? {
        if (text.isEmpty() || text.length > 2624 || width !in 10..128 || height !in 10..128)
            return null
        val rows = (text.length + COLUMNS - 1) / COLUMNS
        val size = width * height * COLUMNS * rows
        if (size > 4 * 1024 * 1024) return null
        val bitmap = Bitmap.createBitmap(width * COLUMNS, height * rows, Bitmap.Config.ALPHA_8)
        try {
            if (bitmap.rowBytes != bitmap.width) return null
            val canvas = Canvas(bitmap)
            val paint = Paint(Paint.ANTI_ALIAS_FLAG or Paint.SUBPIXEL_TEXT_FLAG).apply {
                color = Color.WHITE
                typeface = Typeface.create(Typeface.DEFAULT, 490, false)
                textLocale = Locale.getDefault()
                textSize = min(width, height) * 0.972f
                hinting = Paint.HINTING_OFF
            }
            val bounds = Rect()
            for (i in text.indices) {
                if (!paint.hasGlyph(text[i].toString())) continue
                paint.getTextBounds(text, i, i + 1, bounds)
                if (bounds.isEmpty) continue
                val x = i % COLUMNS * width
                val y = i / COLUMNS * height
                canvas.save()
                canvas.clipRect(x, y, x + width, y + height)
                canvas.translate(x + width * .5f, y + height * .5f)
                canvas.scale(min(1f, (width - 2f) / bounds.width()),
                    min(1f, (height - 2f) / bounds.height()))
                canvas.drawText(text, i, i + 1, -bounds.exactCenterX(), -bounds.exactCenterY(), paint)
                canvas.restore()
            }
            return ByteArray(size).also { bitmap.copyPixelsToBuffer(ByteBuffer.wrap(it)) }
        } finally {
            bitmap.recycle()
        }
    }
}
