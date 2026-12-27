// Licensed under GPLv2 or any later version. See misc/licenses/gplv2.txt.
package org.citra.citra_emu.utils

// Run on the JVM with CiaPlan.kt. Names and versions must never determine the game.
fun main() {
    fun owner(title: String, bytes: Long = 100) =
        CiaItem("uri", "wrong name.zcia", "$title|1|$bytes|-1|Game").addOnProgramId
    check(owner("0004000E801234FF") == 0x00040000801234FFL)
    check(owner("0004008C801234FF") == 0x00040000801234FFL)
    check(owner("0004008C801234FE") != owner("0004000E801234FF"))
    check(owner("00040000801234FF") == null)
    check(owner("00040010801234FF") == null)
    check(owner("0004008C00000000", 0) == null)
    check(owner("0004000EZZZZZZZZ") == null)
    check(owner("") == null)
    println("PASS CIA add-on ownership, variation, non-add-ons, invalid manifests")
}
