// Licensed under GPLv3 or any later version
package org.citra.citra_emu.utils

import org.citra.citra_emu.utils.EmulationSession.Action.*

private fun standby() {
    val game = EmulationSession.begin(42)
    fun step(resumed: Boolean, surface: Boolean, dialog: Boolean = false) =
        game.transition(resumed, surface, dialog)
    check(step(false, true) == NONE)
    check(step(true, true) == START)
    check(step(true, true) == NONE)
    // The surface can vanish before onPause or be restored before onResume.
    check(step(true, false) == PAUSE)
    check(step(false, false) == NONE)
    check(step(false, true) == NONE)
    check(step(true, true) == RESUME)
    check(step(false, true) == PAUSE)
    check(step(true, false) == NONE)
    check(step(true, true) == RESUME)
    game.manualPause = true
    check(step(true, true) == PAUSE)
    check(game.manualSaveAllowed)
    check(step(false, true) == NONE && !game.manualSaveAllowed)
    check(step(true, false) == NONE && !game.manualSaveAllowed)
    check(step(true, true, true) == NONE && !game.manualSaveAllowed)
    check(step(true, true) == NONE && game.manualSaveAllowed)
    game.manualPause = false
    check(step(true, true) == RESUME && !game.manualSaveAllowed)
    check(step(true, true, true) == PAUSE)
    check(step(false, false) == NONE)
    check(step(true, true, true) == NONE)
    check(step(true, true) == RESUME)
    check(step(false, true) == PAUSE)
    val next = EmulationSession.begin(43)
    check(step(true, true) == NONE)
    check(next.transition(true, false, false) == NONE)
    check(next.transition(true, true, false) == START)
    check(next.stop() && next.transition(false, false, false) == NONE)
}

fun main() {
    standby()
    val old = EmulationSession.begin(1)
    check(old.transition(true, true, false) == START)
    check(!old.skipsOverwrite(0) && !old.skipsOverwrite(1))
    old.rememberOverwrite(1)
    check(old.skipsOverwrite(1) && !old.skipsOverwrite(2))
    val failed = SessionExit(1101, 16)
    check(failed.diagnostic == 1101)
    val pendingOldExit = { old.queueExit(failed.activityResult) }
    val pendingOldProgress = { EmulationSession.markReady(old.id) }

    // A new intent invalidates callbacks before the replacement SurfaceView exists.
    val replacement = EmulationSession.begin(2)
    check(!old.skipsOverwrite(1) && !replacement.skipsOverwrite(1))
    replacement.rememberOverwrite(42)
    pendingOldExit()
    check(pendingOldProgress() == null)
    check(!old.stop() && !old.active && old.takeExit() == 0)
    check(replacement.active && replacement.takeExit() == 0)
    check(!old.queueResumeLoad(0) && old.takeResumeLoad() == null)
    check(replacement.queueResumeLoad(3, token = 71L) && !replacement.queueResumeLoad(1))
    check(replacement.takeResumeLoad() == null)
    check(!EmulationSession.deferStateError(old.id, "old"))
    check(EmulationSession.deferStateError(replacement.id, "failed"))
    check(replacement.takeStateError() == "failed" && replacement.takeStateError() == null)
    check(!EmulationSession.accepts(old.id) && EmulationSession.accepts(replacement.id))
    check(replacement.transition(true, true, false) == START)
    check(replacement.transition(true, true, false) == NONE)
    pendingOldExit()
    check(old.takeExit() == 0 && replacement.takeExit() == 0)

    // Retention across rotation: only one worker, ready/exit delivered once after reattach.
    check(EmulationSession.markReady(2) === replacement)
    check(replacement.takeReady() && !replacement.takeReady())
    check(replacement.skipsOverwrite(42) && !replacement.skipsOverwrite(43))
    check(replacement.takeResumeLoad() == EmulationSession.ResumeLoad(3, 0L, 71L))
    check(replacement.takeResumeLoad() == null)
    check(!replacement.queueResumeLoad(0, 0L))
    check(replacement.queueResumeLoad(0, 42L, -19L))
    check(replacement.transition(false, true, false) == PAUSE)
    check(replacement.takeResumeLoad() == null)
    check(replacement.transition(true, true, false) == RESUME)
    check(replacement.takeResumeLoad() == EmulationSession.ResumeLoad(0, 42L, -19L))
    check(EmulationSession.markReady(2) == null)
    replacement.queueExit(1005)
    check(!replacement.takeReady() && EmulationSession.markReady(2) == null)
    check(!replacement.skipsOverwrite(42))
    check(replacement.takeExit() == 1005 && replacement.takeExit() == 0)
    check(EmulationSession.markReady(2) == null)
    replacement.queueExit(16)
    check(replacement.takeExit() == 0 && replacement.ended)
    check(replacement.stop() && !replacement.stop())
    check(!EmulationSession.accepts(2) && EmulationSession.markReady(2) == null)
    replacement.queueExit(16)
    check(replacement.takeExit() == 0 && replacement.transition(false, false, false) == NONE)
    val detached = EmulationSession.begin(3)
    check(EmulationSession.markReady(3) === detached)
    detached.queueExit(16)
    check(detached.active && !detached.canAcceptRequests && !detached.queueResumeLoad(0, 42L))
    check(!detached.takeReady() && detached.takeExit() == 16 && detached.stop())
    println("Old stop, exit and shader callbacks ignored before and after replacement; rotation OK")
}
