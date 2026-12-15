package org.citra.citra_emu.features.input

import org.citra.citra_emu.features.settings.model.*

fun main() {
    val config = CitraSettings()
    config.setGlobal(InputMappingSetting.BUTTON_A, Input(key = 96))
    config.setGlobal(InputMappingSetting.BUTTON_R, Input(axis = 18, direction = 1, threshold = 0.5f))
    config.setGlobal(InputMappingSetting.HOTKEY_COMBO_BUTTON, Input(key = 103))
    config.setGlobal(IntListSetting.COMBO_BUTTON_BUTTONS, listOf(700, 701))
    config.setGlobal(BooleanSetting.SWAP_LEFT_STICK_DPAD, true)
    config.setGlobal(StringSetting.GP_PAD, "v1/104,RAPID,10,701/105,LOCK,8,700,701")
    val snapshot = PadProfile.from(config).bytes()
    val dest = CitraSettings()
    dest.gameId = "TEST"
    dest.setGlobal(InputMappingSetting.BUTTON_A, Input(key = 101))
    dest.setGlobal(InputMappingSetting.BUTTON_L, Input(key = 102))
    dest.setGlobal(StringSetting.GP_PAD, "v1")
    dest.setGlobal(StringSetting.NETWORK_TOKEN, "not-a-controller-field")
    PadProfile.read(snapshot.inputStream()).applyTo(dest)
    check(snapshot.contentEquals(PadProfile.from(dest).bytes()))
    check(dest.get(InputMappingSetting.BUTTON_L)?.empty == true)
    check(dest.get(StringSetting.NETWORK_TOKEN) == "not-a-controller-field")
    check(!snapshot.decodeToString().contains("not-a-controller-field"))
    val bad = snapshot.decodeToString().replace("RAPID", "HOLD").toByteArray()
    for (bytes in listOf(bad, snapshot.copyOf(40), snapshot + snapshot, ByteArray(20000),
        ByteArray(0), "not a profile".toByteArray())) {
        check(runCatching { PadProfile.read(bytes.inputStream()).applyTo(dest) }.isFailure)
        check(snapshot.contentEquals(PadProfile.from(dest).bytes()))
    }
    dest.clearAllOverrides()
    check(dest.get(InputMappingSetting.BUTTON_A) == Input(key = 101))
    check(dest.get(InputMappingSetting.BUTTON_L) == Input(key = 102))
    check(dest.get(StringSetting.GP_PAD) == "v1")
    println("PadProfile round trip, isolation, corruption and inheritance checks passed")
}
