// Licensed under GPLv3 or any later version
package org.citra.citra_emu.utils

fun main() {
    val old = EmulationSession.begin(1)
    check(old.claimWorker())
    val failed = SessionExit(1101, 16)
    check(failed.diagnostic == 1101)
    val pendingOldExit = { old.queueExit(failed.activityResult) }
    val pendingOldProgress = { EmulationSession.markReady(old.id) }

    // A new intent invalidates callbacks before the replacement SurfaceView exists.
    val replacement = EmulationSession.begin(2)
    pendingOldExit()
    check(pendingOldProgress() == null)
    check(!old.stop() && !old.active && old.takeExit() == 0)
    check(replacement.active && replacement.takeExit() == 0)
    check(!old.queueResumeLoad(0) && old.takeResumeLoad() == null)
    check(replacement.queueResumeLoad(3) && !replacement.queueResumeLoad(1))
    check(replacement.takeResumeLoad() == null)
    check(!EmulationSession.deferStateError(old.id, "old"))
    check(EmulationSession.deferStateError(replacement.id, "failed"))
    check(replacement.takeStateError() == "failed" && replacement.takeStateError() == null)
    check(!EmulationSession.accepts(old.id) && EmulationSession.accepts(replacement.id))
    check(replacement.claimWorker() && !replacement.claimWorker())
    pendingOldExit()
    check(old.takeExit() == 0 && replacement.takeExit() == 0)

    // Retention across rotation: only one worker, ready/exit delivered once after reattach.
    check(EmulationSession.markReady(2) === replacement)
    check(replacement.takeReady() && !replacement.takeReady())
    check(replacement.takeResumeLoad() == 3 && replacement.takeResumeLoad() == null)
    check(!replacement.queueResumeLoad(0, 0L))
    check(replacement.queueResumeLoad(0, 42L) && replacement.resumeGeneration == 42L)
    check(replacement.takeResumeLoad() == 0)
    check(EmulationSession.markReady(2) == null)
    replacement.queueExit(1005)
    check(!replacement.takeReady() && EmulationSession.markReady(2) == null)
    check(replacement.takeExit() == 1005 && replacement.takeExit() == 0)
    check(EmulationSession.markReady(2) == null)
    replacement.queueExit(16)
    check(replacement.takeExit() == 0 && replacement.ended)
    check(replacement.stop() && !replacement.stop())
    check(!EmulationSession.accepts(2) && EmulationSession.markReady(2) == null)
    replacement.queueExit(16)
    check(replacement.takeExit() == 0 && !replacement.claimWorker())
    val detached = EmulationSession.begin(3)
    check(EmulationSession.markReady(3) === detached)
    detached.queueExit(16)
    check(detached.active && !detached.canAcceptRequests && !detached.queueResumeLoad(0, 42L))
    check(!detached.takeReady() && detached.takeExit() == 16 && detached.stop())
    println("Old stop, exit and shader callbacks ignored before and after replacement; rotation OK")
}
