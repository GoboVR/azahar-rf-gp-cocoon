"""JVM checks for SettingsFile with synthetic storage. Pass Gradle home and the ini4j jar."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main(gradle, ini):
    lib = Path(gradle) / "lib"
    cp = os.pathsep.join(str(p.resolve()) for p in (
        next(lib.glob("kotlin-stdlib-[0-9]*.jar")),
        next(lib.glob("kotlinx-coroutines-core-jvm-*.jar")), Path(ini)))
    root = Path(__file__).resolve().parents[3]
    android = root / "src/android/app/src/main/java/org/citra/citra_emu"
    settings = (android / "features/settings/utils/SettingsFile.kt").read_text(encoding="utf-8")
    boolean = (android / "features/settings/model/BooleanSetting.kt").read_text(encoding="utf-8")
    for activity in ("activities/EmulationActivity.kt", "ui/main/MainActivity.kt"):
        assert "resetNativeExecutionOnce" not in (android / activity).read_text(encoding="utf-8")
    assert "USE_NATIVE_EXECUTION" not in settings and "NativeExecution_ResetToOff" not in settings
    assert "USE_NATIVE_EXECUTION(SettingKeys.use_native_execution(), CitraSettings.SECTION_CORE, false)" in boolean

    def section(start, stop):
        return settings[settings.index(start):settings.index(stop, settings.index(start))]

    parser = boolean[boolean.index("internal fun parse("):].split("\n        }", 1)[0] + "\n        }"
    code = STUBS.replace("BOOLEAN_PARSER", parser)
    code += section("    private fun openInput(", "    private fun writeLegacyGraphics(")
    code += section("    suspend fun saveChanges(", "    private fun getSettingsFile")
    with tempfile.TemporaryDirectory() as tmp:
        test = Path(tmp) / "SettingsTest.kt"
        jar = Path(tmp) / "test.jar"
        app = Path(tmp) / "CitraApplication.kt"
        app.write_text(APP, encoding="utf-8")
        test.write_text(code + TEST, encoding="utf-8")
        subprocess.run(["java", "-cp", lib / "*", "org.jetbrains.kotlin.cli.jvm.K2JVMCompiler",
                        "-no-stdlib", "-no-reflect", "-cp", cp, test, app,
                        android / "utils/ShaderPack.kt", "-d", jar], check=True)
        subprocess.run(["java", "-Dpack.root=" + tmp, "-cp", cp + os.pathsep + str(jar), "SettingsTestKt"],
                       check=True, timeout=30)


APP = r"""
package org.citra.citra_emu
import java.io.File
object CitraApplication {
    val appContext get() = this
    val filesDir = File(System.getProperty("pack.root"))
    val cacheDir = filesDir
    fun getExternalFilesDir(type:String?):File? = null
}
"""

STUBS = r"""
import java.io.*
import java.util.concurrent.CountDownLatch
import kotlinx.coroutines.*
import org.ini4j.Wini
import org.citra.citra_emu.utils.ShaderPack
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

class Uri(val filename:String) {
    val uri get() = this
    val scheme = "content"
    val path: String? = null
}
typealias DocumentFile = Uri
typealias Context = CitraApplication
class SettingsActivityView { fun onSettingsFileNotFound(): Nothing = error("missing file") }
val global = Uri("config.ini")
var game = Uri("A.ini")
val disk = mutableMapOf<Uri,String>()
var failRead:Uri? = null
var failWrite:Uri? = null
val started = CompletableDeferred<Unit>()
val release = CountDownLatch(1)
var slow = false
object Resolver {
    fun openInputStream(file:Uri) = if (file == failRead) null else disk.getValue(file).byteInputStream()
    fun openOutputStream(file:Uri, mode:String): OutputStream? {
        check(mode == "wt")
        if (file == failWrite) return null
        if (slow) { started.complete(Unit); release.await() }
        return object : ByteArrayOutputStream() {
            override fun close() { disk[file] = toString() }
        }
    }
}
object CitraApplication { val appContext get() = this; val contentResolver = Resolver }
object Log { fun error(message:String) = Unit }
open class AbstractSetting<T>(val key:String) {
    val section = "Core"
    fun valueToString(value:T) = value.toString()
    open fun valueFromString(string:String):T? = null
}
object BooleanSetting : AbstractSetting<Boolean>("nce") {
    override fun valueFromString(string: String) = parse(string)
    BOOLEAN_PARSER
}
const val LEGACY_SMART = "gp_smart_2d"
const val LEGACY_HD = "gp_ui_hd_level"
object StringSetting { val SHADER_PRESET = AbstractSetting<String>("preset") }
class CitraSettings {
    companion object { const val SECTION_RENDERER = "Renderer" }
    // Graphics migration is exercised with the real settings model in graphics_migration.py.
    fun migrateGraphics(game:Boolean, smart:Boolean?, hd:Int?) = Unit
    var gameId = "A"
    val published = mutableSetOf<String>()
    val values = mutableMapOf<String, Any?>()
    fun hasOverride(setting:AbstractSetting<*>) = setting.key == "bottom"
    fun <T> setGlobal(setting:AbstractSetting<T>, value:T) {
        published.add(setting.key)
        values[setting.key] = value
    }
    fun <T> setOverride(setting:AbstractSetting<T>, value:T) = setGlobal(setting, value)
}
object SettingsFile {
    fun findSettingByKey(key:String) = BooleanSetting.takeIf { key == "nce" }
    fun findPerAppSettingsFile(id:String) = game.takeIf { it in disk }
    const val FILE_NAME_CONFIG = "config"
    const val CUSTOM_DIR_NAME_CONFIG = "custom"
    fun getSettingsFile(name:String) = global
    fun getOrCreatePerAppSettingsFile(id:String) = game
"""

TEST = r"""
}
private fun checkShaderPack() {
    val target = ShaderPack.folder
    val backup = File(target.parentFile, "slang.previous")
    val zip = File(System.getProperty("pack.root"), "pack.zip")
    val selected = "crt/grid.slangp"
    fun pack(name:String, text:String) {
        ZipOutputStream(zip.outputStream()).use {
            it.putNextEntry(ZipEntry(name))
            it.write(text.toByteArray())
        }
    }
    check(ShaderPack.recover() && !ShaderPack.available(selected))
    pack(selected, "old")
    ShaderPack.install(zip) { false }
    check(ShaderPack.available(selected) && ShaderPack.presets() == listOf(selected))
    File(target, "presets.txt").writeText("missing.slangp\n../bad.slangp")
    check(ShaderPack.presets() == listOf(selected))
    check(target.renameTo(backup) && ShaderPack.recover())
    for (name in listOf("../outside.slangp", "no-preset.txt", "empty.slangp")) {
        pack(name, if (name == "empty.slangp") "" else "invalid")
        check(runCatching { ShaderPack.install(zip) { false } }.exceptionOrNull() is IOException)
        check(File(target, selected).readText() == "old")
    }
    pack(selected, "new")
    var calls = 0
    check(runCatching { ShaderPack.install(zip) { ++calls == 3 } }.exceptionOrNull() is ShaderPack.Cancelled)
    check(File(target, selected).readText() == "old")
    // Force the final rename to fail after moving the installed pack aside.
    calls = 0
    check(runCatching {
        ShaderPack.install(zip) {
            if (++calls == 3) check(File(target.parentFile, "slang.new").deleteRecursively())
            false
        }
    }.exceptionOrNull() is IOException)
    check(File(target, selected).readText() == "old" && !backup.exists())
    ShaderPack.install(zip) { false }
    check(File(target, selected).readText() == "new" && !backup.exists())
    check(File(target, selected).delete() && !ShaderPack.available(selected))
    check(ShaderPack.presets().isEmpty())
    println("PASS shader pack missing, index repair, rollback, cancellation and recovery")
}
fun main() = runBlocking {
    checkShaderPack()
    val old = "[Core]\nnce=true\n[Renderer]\ngraphics_api=1\n"
    val settings = CitraSettings()
    disk[global] = old
    disk[game] = old
    val options = listOf(null, "", "true", "false", "1", "0")
    fun ini(raw:String?) = "[Core]\nscale=5\n" + (raw?.let { "nce=$it\n" } ?: "")
    for (globalRaw in options) for (gameRaw in options) {
        disk[global] = ini(globalRaw)
        disk[game] = ini(gameRaw)
        val before = disk.toMap()
        repeat(2) {
            val loaded = CitraSettings()
            SettingsFile.loadGlobalSettings(loaded)
            SettingsFile.loadCustomSettings(loaded, "A")
            val raw = gameRaw?.ifEmpty { null } ?: globalRaw
            check((loaded.values["nce"] ?: false) == (raw == "true" || raw == "1"))
            check(disk == before)
        }
    }
    disk[global] = old
    disk[game] = old
    val changes = mapOf<AbstractSetting<*>,Any>(
        AbstractSetting<Int>("scale") to 5, AbstractSetting<Int>("bottom") to 4)
    failWrite = game
    settings.published.clear()
    check(!SettingsFile.saveChanges(settings, changes))
    check(settings.published == setOf("scale"))
    failWrite = null
    settings.published.clear()
    slow = true
    val job = launch { SettingsFile.saveChanges(settings, changes) }
    started.await()
    settings.gameId = "B"
    job.cancel()
    release.countDown()
    job.join()
    check(settings.published == setOf("scale") && "bottom" in disk.getValue(game))
    check(disk.values.all { Wini(it.byteInputStream())["Core"]!!["nce"] == "true" })
    check(disk.values.all { Wini(it.byteInputStream())["Renderer"]!!["graphics_api"] == "1" })
    println("PASS 36 NCE combinations twice, unchanged INIs, legacy renderer, partial save, cancellation and game switch")
}
"""


if __name__ == "__main__":
    main(*sys.argv[1:])
