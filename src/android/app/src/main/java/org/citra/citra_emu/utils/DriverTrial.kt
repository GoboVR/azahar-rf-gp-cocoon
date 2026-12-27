// Licensed under GPLv3 or any later version
package org.citra.citra_emu.utils

import java.io.File
import java.io.IOException
import java.io.InputStream
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.security.MessageDigest
import java.util.concurrent.locks.ReentrantLock
import kotlin.concurrent.withLock

/** A separate record for each source. A failed probe must not disable the other driver. */
internal object DriverTrial {
    // Matches DriverLoad in native.cpp. Native already opens the system loader on failure.
    const val UNAVAILABLE = 0
    const val SYSTEM = 1
    const val REQUESTED = 2

    enum class Issue { NONE, INVALID, FAILED, INTERRUPTED, STORAGE }

    data class Result(val loader: Int, val issue: Issue = Issue.NONE)

    fun load(
        record: File,
        key: String,
        retry: Boolean,
        system: () -> Int,
        coldStart: Boolean = false,
        candidate: (probe: Boolean) -> Int
    ): Result {
        val previous = try {
            if (!retry && record.isFile) record.readText() else ""
        } catch (_: IOException) {
            return Result(system(), Issue.STORAGE)
        }
        when (previous) {
            "running $key" -> return Result(system(), Issue.INTERRUPTED)
            "blocked $key" -> return Result(system(), Issue.FAILED)
            // Includes records from 1.1.2. Only a loader that returned normally gets
            // one automatic retry, at the next process start, never in a crash loop.
            "fails $key" -> if (!coldStart) return Result(system(), Issue.FAILED)
        }
        val probe = previous != "works $key"
        if (probe) {
            try {
                publish(record, "running $key")
            } catch (_: IOException) {
                return Result(system(), Issue.STORAGE)
            }
        }
        val loader = candidate(probe)
        val works = loader == REQUESTED
        if (probe || !works) {
            try {
                val status = when {
                    works -> "works"
                    retry || previous == "fails $key" -> "blocked"
                    else -> "fails"
                }
                publish(record, "$status $key")
            } catch (_: IOException) {
                return Result(loader, Issue.STORAGE)
            }
        }
        return Result(loader, if (works) Issue.NONE else Issue.FAILED)
    }

    // Preserve the last complete record, especially "running", on a short write or exit.
    private fun publish(record: File, value: String) {
        val next = File(record.parentFile, record.name + ".new")
        next.outputStream().use {
            it.write(value.toByteArray())
            it.fd.sync()
        }
        Files.move(
            next.toPath(), record.toPath(),
            StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING
        )
    }
}

/**
 * Serialized by GpuDriverHelper. A directory at the final path is a committed selection,
 * including an empty directory for the built-in default. Only a missing path needs rollback.
 */
internal class DriverSelection(
    private val target: File,
    private val removeBackup: (File) -> Boolean = { it.deleteRecursively() },
    private val warn: (String) -> Unit
) {
    private val backup = File(target.parentFile, "gpu_driver_previous")
    private val staged = File(target.parentFile, "gpu_driver_staged")

    fun recover(): Boolean {
        if (target.exists()) {
            if (!target.isDirectory) return false
            discardPrevious()
            return true
        }
        return !backup.exists() || (backup.isDirectory && backup.renameTo(target))
    }

    private fun discardPrevious() {
        if (!backup.exists()) return
        val removed = try {
            removeBackup(backup)
        } catch (_: SecurityException) {
            false
        }
        if (!removed) warn("Previous driver cleanup pending")
    }

    fun replace(prepare: (File) -> Boolean): Boolean {
        if (!recover() || !target.isDirectory || backup.exists()) return false
        if (!staged.deleteRecursively() || !staged.mkdir()) return false
        try {
            if (!prepare(staged) || !target.renameTo(backup)) return false
            if (!staged.renameTo(target)) {
                if (!backup.renameTo(target)) warn("Driver restore pending")
                return false
            }
            discardPrevious()
            return true
        } finally {
            if (!staged.deleteRecursively()) warn("Staged driver cleanup pending")
        }
    }
}

/** Keep every source package until the replacement has actually become active. */
internal object DriverChanges {
    data class Result<T>(val applied: Boolean, val retained: List<T>)

    fun <T> apply(deleting: List<T>, activate: () -> Boolean, delete: (T) -> Boolean): Result<T> {
        if (!attempt(activate)) return Result(false, deleting)
        return Result(true, deleting.filterNot { item -> attempt { delete(item) } })
    }

    private fun attempt(action: () -> Boolean): Boolean = try {
        action()
    } catch (_: IOException) {
        false
    } catch (_: SecurityException) {
        false
    }
}

/** Register before dispatch. Only the native emulation worker waits, never the UI thread. */
internal object DriverSwitchGate {
    private val lock = ReentrantLock()
    private val idle = lock.newCondition()
    private var pending = 0

    fun begin(): AutoCloseable {
        var released = false
        lock.withLock { pending++ }
        return AutoCloseable {
            lock.withLock {
                if (!released) {
                    released = true
                    if (--pending == 0) idle.signalAll()
                }
            }
        }
    }

    fun awaitReady() {
        lock.withLock {
            while (pending != 0) idle.awaitUninterruptibly()
        }
    }
}

/** Only compare on a pending deletion. Equal labels alone cannot prove an undo is safe. */
internal fun driverDigest(input: InputStream): ByteArray = input.use {
    val hash = MessageDigest.getInstance("SHA-256")
    val buffer = ByteArray(DEFAULT_BUFFER_SIZE)
    while (true) {
        val count = it.read(buffer)
        if (count < 0) break
        hash.update(buffer, 0, count)
    }
    hash.digest()
}
