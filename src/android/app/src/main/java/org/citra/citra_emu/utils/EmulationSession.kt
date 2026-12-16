// Licensed under GPLv3 or any later version
package org.citra.citra_emu.utils

// One owner for the emulator. Retained by the Activity ViewModel across rotation.
// Only the main thread changes ownership or delivers UI events. Workers may read it.
internal class EmulationSession private constructor(val id: Long) {
    private enum class Stage { STARTING, READY_PENDING, READY, ENDED }
    private var stage = Stage.STARTING
    private var dispatched = false
    private var pendingExit = 0
    private var pendingStateError: String? = null
    private var resumeSlot: Int? = null

    var resumeGeneration = 0L
        private set

    fun queueResumeLoad(slot: Int, generation: Long = 0L): Boolean {
        if (!canAcceptRequests || slot < 0 || resumeSlot != null) return false
        if (stage == Stage.READY && generation == 0L) return false
        // Before the launch callback there is no running generation to bind yet.
        resumeGeneration = if (stage == Stage.READY) generation else 0L
        resumeSlot = slot
        return true
    }

    fun takeResumeLoad(): Int? {
        if (!active || stage != Stage.READY) return null
        return resumeSlot.also { resumeSlot = null }
    }

    fun takeStateError(): String? {
        if (!active) return null
        return pendingStateError.also { pendingStateError = null }
    }

    // An ended session still owns its pending exit until the UI consumes it.
    val active get() = current === this
    val ended get() = stage == Stage.ENDED
    val canAcceptRequests get() = active && !ended

    fun claimWorker(): Boolean {
        if (!canAcceptRequests || dispatched) return false
        dispatched = true
        return true
    }

    fun stop(): Boolean {
        if (!active) return false
        current = null
        return true
    }

    fun takeReady(): Boolean {
        if (!active || stage != Stage.READY_PENDING) return false
        stage = Stage.READY
        return true
    }

    fun queueExit(result: Int) {
        if (canAcceptRequests && result != 0) {
            stage = Stage.ENDED
            pendingExit = result
        }
    }

    fun takeExit(): Int {
        if (!active) return 0
        return pendingExit.also { pendingExit = 0 }
    }

    companion object {
        @Volatile
        private var current: EmulationSession? = null

        fun begin(id: Long): EmulationSession = EmulationSession(id).also { current = it }

        fun deferStateError(id: Long, message: String): Boolean {
            val owner = current ?: return false
            if (owner.id != id || owner.ended) return false
            owner.pendingStateError = message
            return true
        }

        fun accepts(id: Long) = current?.id == id

        // Completion may arrive between two Activity instances during a configuration change.
        fun markReady(id: Long): EmulationSession? {
            val owner = current ?: return null
            if (owner.id != id || owner.ended || owner.stage == Stage.READY) return null
            owner.stage = Stage.READY_PENDING
            return owner
        }
    }
}
