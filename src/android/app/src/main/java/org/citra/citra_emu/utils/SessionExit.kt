// Licensed under GPLv3 or any later version
package org.citra.citra_emu.utils

// Ordinary loader errors already have their own UI. Fatal core errors have already
// shown a dialog in onCoreError and need an archive plus a quiet activity finish.
internal class SessionExit(result: Int, shutdown: Int) {
    val saveFailed = result == 1103
    val diagnostic = if (result in 1001..1007 || result == 1101 || result == 1102) result else 0
    val activityResult = if (saveFailed || result == 1101 || result == 1102) shutdown else result
}
