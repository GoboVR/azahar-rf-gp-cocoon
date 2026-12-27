"""JVM regression for Android settings. Pass the Gradle home and ini4j jar to Python."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def main(gradle, ini):
    lib = Path(gradle).resolve() / "lib"
    cp = os.pathsep.join(map(str, (next(lib.glob("kotlin-stdlib-[0-9]*.jar")),
                                   next(lib.glob("kotlinx-coroutines-core-jvm-*.jar")), ini)))
    src = Path(__file__).resolve().parents[1] / "main/java/org/citra/citra_emu/features/settings"
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        # JNI key lookup and Android document access are unavailable on the JVM.
        keys = (src / "SettingKeys.kt").read_text(encoding="utf-8")
        keys = re.sub(r"external fun (\w+)\(\): String", r'fun \1() = "\1"', keys)
        (work / "SettingKeys.kt").write_text(keys, encoding="utf-8")
        for i, stub in enumerate(STUBS.strip().split("\n\n")):
            (work / f"Stub{i}.kt").write_text(stub, encoding="utf-8")
        (work / "Test.kt").write_text(TEST, encoding="utf-8")
        jar = work / "test.jar"
        sources = [src / "model" / (s + ".kt") for s in
                   ("AbstractSetting", "IntSetting", "BooleanSetting", "CitraSettings")]
        subprocess.run(["java", "-cp", lib / "*", "org.jetbrains.kotlin.cli.jvm.K2JVMCompiler",
                        "-no-reflect", "-no-stdlib", "-cp", cp, *work.glob("*.kt"), *sources,
                        src / "utils/SettingsFile.kt", "-d", jar], check=True)
        subprocess.run(["java", "-cp", cp + os.pathsep + str(jar), "TestKt"], check=True)


STUBS = r"""
package android.net
object Uri { fun parse(value:String) = value }

package android.content
import java.io.ByteArrayOutputStream
class Context {
    val contentResolver get() = this
    fun openInputStream(uri:androidx.documentfile.provider.MockUri) = disk[uri.value]?.byteInputStream()
    fun openOutputStream(uri:androidx.documentfile.provider.MockUri, mode:String) = object: ByteArrayOutputStream() {
        override fun close() { disk[uri.value] = toString() }
    }
    fun getString(vararg args:Any?) = ""
    companion object { val disk = mutableMapOf<String,String>() }
}

package androidx.documentfile.provider
import android.content.Context
class MockUri(val value:String) { val scheme="content"; val path:String?=null }
class DocumentFile(val name:String) {
    val uri=MockUri(name)
    fun findFile(name:String) = DocumentFile(name).takeIf { !name.endsWith(".ini") || name in Context.disk }
    fun createDirectory(name:String) = DocumentFile(name)
    fun createFile(type:String, name:String) = DocumentFile(name)
    fun delete() = Context.disk.remove(name) != null
    companion object { fun fromFile(file:java.io.File)=DocumentFile(file.path); fun fromTreeUri(ctx:Context, uri:String) = DocumentFile(uri) }
}

package org.citra.citra_emu
object CitraApplication {
    val appContext = android.content.Context()
    val documentsTree get() = this
    fun setRoot(uri:String) = Unit
}
object R { object string { const val error_saving = 0 } }
object NativeLibrary {
    fun addDefaultSetting(key:String, value:String) = Unit
    fun createConfigFile() = Unit
}

package org.citra.citra_emu.utils
object BuildUtil { const val storageProfile = "" }
object DirectoryInitialization {
    fun userRootRawDir():java.io.File? = null
    const val userDirectory = ""
    const val userPath = ""
    fun setCitraUserDirectory() = true
}
object Log { fun error(message:String):Nothing = kotlin.error(message) }

package org.citra.citra_emu.display
enum class ScreenLayout(val int:Int = 0) { LARGE_SCREEN }
enum class PortraitScreenLayout(val int:Int = 0) { TOP_FULL_WIDTH }

package org.citra.citra_emu.features.input
class Input
object InputMappingManager {
    fun rebind(setting:Any, value:Input?) = Unit
    fun clear() = Unit
    fun rebuild() = Unit
}

package org.citra.citra_emu.features.settings.ui
class SettingsActivityView {
    fun onSettingsFileNotFound():Nothing = error("missing file")
    fun showToastMessage(message:String, long:Boolean) = Unit
}

package org.citra.citra_emu.features.settings.model
abstract class InputMappingSetting: AbstractSetting<org.citra.citra_emu.features.input.Input> {
    companion object { fun values() = emptyList<InputMappingSetting>() }
}
object StringSetting { val SHADER_PRESET = IntSetting.FRAME_LIMIT; fun values() = emptyList<AbstractSetting<*>>() }
object IntListSetting { val COMBO_BUTTON_BUTTONS = IntSetting.FRAME_LIMIT; fun values() = emptyList<AbstractSetting<*>>() }
object FloatSetting { fun values() = emptyList<AbstractSetting<*>>() }
"""

TEST = r"""
import android.content.Context.Companion.disk
import org.citra.citra_emu.features.settings.model.CitraSettings
import org.citra.citra_emu.features.settings.model.IntSetting.*
import org.citra.citra_emu.features.settings.utils.SettingsFile
import org.ini4j.Wini

fun main() {
    fun load(game:Boolean = true) = CitraSettings().also {
        SettingsFile.loadGlobalSettings(it)
        if (game) SettingsFile.loadCustomSettings(it, "A")
    }
    fun start(global:String, game:String) {
        disk["config.ini"] = "[Renderer]\n$global\n"
        disk["A.ini"] = "[Renderer]\n$game\n"
    }
    fun CitraSettings.expect(sampling:Int, filter:Int) {
        check(get(TEXTURE_SAMPLING) == sampling && get(TEXTURE_FILTER) == filter) {
            "expected $sampling/$filter, got ${get(TEXTURE_SAMPLING)}/${get(TEXTURE_FILTER)}"
        }
    }
    for ((saved, expected) in listOf(0, 1, 1, 3).withIndex()) {
        start("texture_sampling=5\ngp_font_mode=$saved\ngp_ai_mode=2", "")
        val global = load(false)
        check(global.get(GP_FONT_MODE) == expected && global.get(GP_AI_MODE) == 2)
        SettingsFile.saveGlobalFile(global)
        check(load().get(GP_FONT_MODE) == expected)
    }
    start("gp_ui_hd_level=2", "")
    check(load().get(GP_FONT_MODE) == 1)
    val manual = "texture_sampling=0\ngp_ui_hd_level=3\ntexture_filter=0"
    val filtered = "texture_filter=2"
    start(manual, filtered)
    repeat(2) {
        val s = load()
        s.expect(0, 2)
        check(s.filterControlsSampling())
        check(s.getGlobalOrDefault(TEXTURE_SAMPLING) == 5)
        check(!s.hasOverride(TEXTURE_SAMPLING))
        SettingsFile.saveCustomFile(s)
        check(Wini(disk.getValue("A.ini").byteInputStream())["Renderer"]!!["texture_sampling"] == null)
        s.clearOverride(TEXTURE_FILTER)
        s.expect(5, 0)
        SettingsFile.saveGlobalFile(s)
        load(false).expect(5, 0)
    }
    val selected = load(false)
    selected.setBySettingsContext(TEXTURE_SAMPLING, 5)
    check(!selected.filterControlsSampling())
    SettingsFile.saveGlobalFile(selected)
    load().expect(5, 2)
    val pinned = load()
    pinned.setBySettingsContext(TEXTURE_SAMPLING, 0)
    SettingsFile.saveCustomFile(pinned)
    val restored = load()
    restored.expect(0, 2)
    restored.clearOverride(TEXTURE_SAMPLING)
    restored.expect(5, 2)
    SettingsFile.saveCustomFile(restored)
    load().expect(5, 2)
    start(manual.replace("filter=0", "filter=2"), "texture_filter=0")
    val suppressed = load(false)
    suppressed.expect(0, 2)
    suppressed.setBySettingsContext(TEXTURE_FILTER, 0)
    suppressed.expect(5, 0)
    load().expect(5, 0)
    start(manual, "texture_sampling=0")
    load().expect(0, 0)
    start(manual.replace("sampling=0", "sampling=1"), "texture_filter=0")
    load().expect(1, 0)
    check(!load().filterControlsSampling())
    start("texture_sampling=0\ngp_smart_2d=true", "gp_smart_2d=false")
    repeat(2) {
        val s = load(false)
        s.expect(5, 0)
        check(!s.filterControlsSampling())
        check(s.get(GP_BASE_SAMPLING) == 3)
        load().expect(0, 0)
        SettingsFile.saveGlobalFile(s)
    }
    val game = load()
    SettingsFile.saveCustomFile(game)
    load().expect(0, 0)
    game.clearOverride(TEXTURE_SAMPLING)
    game.expect(5, 0)
    SettingsFile.saveCustomFile(game)
    load().expect(5, 0)
    start("texture_sampling=5\ngp_base_sampling=4", "gp_ui_hd_level=0")
    load().expect(4, 0)
    val gp = "texture_sampling=5\ntexture_filter=1\ngp_font_mode=1"
    val hd = "gp_ui_hd_level=3"
    start(gp, hd + "\ntexture_sampling=\ntexture_filter=")
    repeat(2) {
        val s = load()
        s.expect(5, 1)
        check(!s.hasOverride(TEXTURE_SAMPLING) && s.filterControlsSampling())
        check(s.get(GP_FONT_MODE) == 3 && s.isLegacyDerived(GP_FONT_MODE))
        check(s.getGlobalOrDefault(GP_FONT_MODE) == 1)
        s.setOverride(RESOLUTION_FACTOR, 5)
        SettingsFile.saveCustomFile(s)
        val keys = Wini(disk.getValue("A.ini").byteInputStream())["Renderer"]!!.keys
        check(keys == setOf("gp_ui_hd_level", RESOLUTION_FACTOR.key)) { keys }
    }
    val customized = load()
    customized.setOverride(GP_AI_MODE, 0) // explicitly pin the same value as the old level
    customized.clearOverride(TEXTURE_SAMPLING)
    SettingsFile.saveCustomFile(customized)
    load().also {
        check(it.get(GP_FONT_MODE) == 1 && !it.isLegacyDerived(GP_FONT_MODE))
        check(it.hasOverride(GP_AI_MODE) && it.get(GP_AI_MODE) == 0)
    }
    for (value in 0..5) {
        start(gp, "$hd\ntexture_sampling=$value\ngp_font_mode=2")
        repeat(2) {
            val s = load()
            s.expect(value, 1)
            check(s.hasOverride(TEXTURE_SAMPLING) && s.hasOverride(GP_FONT_MODE))
            check(s.get(GP_FONT_MODE) == 1 && !s.isLegacyDerived(GP_FONT_MODE))
            SettingsFile.saveCustomFile(s)
        }
    }
    start(gp, "$hd\ntexture_filter=1")
    load().expect(3, 1)
    start(gp, "$hd\ntexture_filter=0")
    load().expect(5, 0)
    start(gp, hd)
    load().also {
        it.setOverride(TEXTURE_SAMPLING, 5)
        SettingsFile.saveCustomFile(it)
    }
    load().also {
        check(!it.hasLegacySampling() && it.get(GP_FONT_MODE) == 3 && it.get(GP_AI_MODE) == 0)
    }
    start(manual.replace("filter=0", "filter=2"), "texture_filter=0\ntexture_sampling=3")
    check(load().inheritedSampling() == 5)
    start("gp_ui_hd_level=3", "texture_filter=")
    load().expect(5, 0)
    SettingsFile.saveGlobalFile(load(false))
    load().expect(5, 0)
    println("PASS graphics migration, filter-only overrides, save order, explicit GP, clear and restart")
}
"""


if __name__ == "__main__":
    main(*sys.argv[1:])
