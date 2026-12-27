// Licensed under GPLv3 or any later version

package org.citra.citra_emu.utils

import java.io.File
import java.io.InputStream

/** Each package owns two files per tree. Library-only starts reuse the idle file. */
internal class GameLogs(private val packageName: String, previousSlot: Int) {
    private fun name(index: Int) = "azahar_log.$packageName.$index.txt"

    val previous = previousSlot.takeIf { it in 0..1 }?.let(::name)
    val slot = if (previousSlot == 0) 1 else 0
    val current = name(slot)
    @Volatile private var started = false

    fun begin(): Boolean {
        if (started) return false
        started = true
        return true
    }

    fun forSharing() = if (started) current else previous ?: current
}

/** Copy the selected session so a receiver can read it even after log rotation. */
internal fun createLogSnapshot(
    cacheDir: File,
    open: () -> InputStream?
): File? {
    val dir = File(cacheDir, "shared-logs")
    if (!dir.isDirectory && !dir.mkdirs()) return null
    dir.listFiles()?.filter { it.isFile }?.sortedByDescending { it.lastModified() }
        ?.drop(2)?.forEach { it.delete() }

    return open()?.use { input ->
        val snapshot = File.createTempFile("azahar_log-", ".txt", dir)
        var complete = false
        try {
            complete = snapshot.outputStream().use { input.copyTo(it) } > 0
            snapshot.takeIf { complete }
        } finally {
            if (!complete) snapshot.delete()
        }
    }
}
