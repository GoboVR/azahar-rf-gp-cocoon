"""Run the library scanner and binary cache on the JVM with synthetic documents."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


APP = Path(__file__).resolve().parents[3] / "src/android/app/src/main/java/org/citra/citra_emu"


def source(name, start, end=None):
    text = (APP / (name + ".kt")).read_text(encoding="utf-8")
    index = text.index(start)
    return text[index:text.index(end, index) if end else None]


def main(gradle):
    lib = Path(gradle) / "lib"
    cp = os.pathsep.join(str(next(lib.glob(pattern))) for pattern in
                         ("kotlin-stdlib-[0-9]*.jar", "kotlinx-coroutines-core-jvm-*.jar"))
    code = STUBS + source("model/Game", "class Game(", "    val launchIntent").replace(": Parcelable", "")
    code += source("model/Game", "    override fun equals")
    code += source("utils/GameMetadataCache", "object GameMetadataCache")
    code += source("utils/GameHelper", "object GameHelper", "    private fun getGame(") + "}\n"
    code += source("adapters/GameAdapter", "        override fun areItemsTheSame(oldItem: Game",
                   "\n    }\n}").replace("override fun", "fun") + "\n"
    code += source("viewmodel/GamesViewModel", "    private fun setGames(", "    fun setSearchedGames(")
    code += source("viewmodel/GamesViewModel", "class GamesViewModel").replace(
        " : ViewModel()", "(private val viewModelScope: CoroutineScope)")
    with tempfile.TemporaryDirectory() as temp:
        test = Path(temp) / "Library.kt"
        jar = Path(temp) / "test.jar"
        test.write_text(code + TEST, encoding="utf-8")
        subprocess.run(["java", "-cp", lib / "*", "org.jetbrains.kotlin.cli.jvm.K2JVMCompiler",
                        "-no-stdlib", "-no-reflect", "-cp", cp, test, APP / "utils/CiaPlan.kt",
                        "-d", jar], check=True)
        for phase in ("cold", "warm"):
            subprocess.run(["java", "-Dlibrary.dir=" + temp, "-cp", cp + os.pathsep + str(jar),
                            "org.citra.citra_emu.utils.LibraryKt", phase], check=True, timeout=20)


STUBS = '''
package org.citra.citra_emu.utils
import java.io.*
import java.util.Locale
import java.util.UUID
import java.util.concurrent.CountDownLatch
import kotlinx.coroutines.*
import kotlinx.coroutines.flow.*

annotation class IgnoredOnParcel
val _games = MutableStateFlow(emptyList<Game>())
object Context { val cacheDir = File(System.getProperty("library.dir")) }
object CitraApplication { val appContext = Context }
object BuildUtil { const val isGooglePlayBuild = false }
object SystemClock { fun elapsedRealtime() = 0L }
object Log { fun info(s: String) = println(s); fun warning(s: String): Nothing = error(s) }
object Json { inline fun <reified T> decodeFromString(raw: String): T = error(raw) }
object PreferenceManager { fun getDefaultSharedPreferences(context: Context) = SharedPreferences }
object SharedPreferences {
    fun getStringSet(k: String, default: Set<String>) = default
    val times = mutableMapOf<String, Long>()
    val all get() = times
    fun getBoolean(k: String, default: Boolean) = times[k]?.let { it != 0L } ?: default
    fun contains(k: String) = k in times
    fun getLong(k: String, default: Long) = times[k] ?: default
    fun putLong(k: String, v: Long) = apply { times[k] = v }
    fun putBoolean(k: String, v: Boolean) = putLong(k, if (v) 1L else 0L)
    fun edit() = this
    fun remove(k: String) = this
    fun apply() = Unit
}
object DirectoryInitialization { fun userRootRawDir(): File? = null }
data class Uri(val path: String) {
    override fun toString() = path
    companion object { fun parse(s: String) = Uri(s) }
}
class CheapDocument(val uri: Uri, val lastModified: Long = 1) {
    val filename = uri.path.substringAfterLast('/')
    val isDirectory = false
    val size = 100L
    val extension = "cia"
}
val first = Uri("a/game.cia")
val second = Uri("b/game.cia")
val update = Uri("b/update.cia")
var stamp = 1L
object GameFolders {
    val folders = listOf(Uri("root"), Uri("b"))
    fun identify(uri: Uri) = uri.path
}
object FileUtil {
    var onScan: () -> Unit = {}
    var extra = emptyList<CheapDocument>()
    fun listFiles(folder: Uri): List<CheapDocument> {
        val common = listOf(CheapDocument(second, stamp), CheapDocument(update))
        if (folder.path != "root") return common
        onScan()
        return listOf(CheapDocument(first)) + common + extra
    }
}
object CiaDocuments { fun open(c: Context, u: Uri, f: (Uri) -> String) = f(u) }
const val id = 0x00040000801234FFL
object NativeLibrary {
    fun inspectCia(uri: Uri) = "0004000E801234FF|1|100|-1|Update"
    fun getInstalledGamePaths() = emptyList<Game>()
}
fun getGame(uri: Uri, isInstalled: Boolean, mediaType: Game.MediaType,
            knownFilename: String) = Game(valid = uri != update, path = "!" + uri.path,
    titleId = id, title = "Same", filename = knownFilename, icon = intArrayOf(1, 2))
'''


TEST = '''
private fun checkGameEquality() {
    fun game(path: String = "Aa", icon: IntArray? = intArrayOf(1, 2), valid: Boolean = true,
             compressed: Boolean = false, insertable: Boolean = false) =
        Game(filename = "same.cia", path = path, icon = icon, valid = valid,
            isCompressed = compressed, isInsertable = insertable)
    val first = game()
    val same = game()
    check(first == same && first.hashCode() == same.hashCode())
    setGames(listOf(first))
    setGames(listOf(same))
    check(_games.value.single() === first)
    val collision = game(path = "BB")
    check(first.path.hashCode() == collision.path.hashCode())
    for (changed in listOf(collision, game(icon = null), game(icon = intArrayOf(2, 1)),
                           game(compressed = true), game(valid = false), game(insertable = true))) {
        check(!areContentsTheSame(first, changed))
        setGames(listOf(first))
        setGames(listOf(changed))
        check(_games.value.single() === changed)
    }
}

private fun checkRefresh(directoryChanged: Boolean) = runBlocking {
    var scans = 0
    val started = CompletableDeferred<Unit>()
    val release = CountDownLatch(1)
    FileUtil.onScan = {
        if (++scans == 1) {
            started.complete(Unit)
            release.await()
        }
    }
    val vm = GamesViewModel(this)
    started.await()
    vm.reloadGames(directoryChanged)
    vm.reloadGames(false)
    release.countDown()
    vm.isReloading.first { !it }
    check(scans == 2 && vm.shouldSwapData.value == directoryChanged)
    FileUtil.onScan = {}
}

fun main(args: Array<String>) {
    checkGameEquality()
    val cached = GameMetadataCache.loadInitialGames()
    val paths = listOf("!a/game.cia", "!b/game.cia")
    if (args.single() == "cold") check(cached.isEmpty()) else check(cached.map { it.path } == paths)
    val times = SharedPreferences.times
    times["game.cia_LastPlayed"] = 123L
    val games = GameHelper.getGames()
    check(games.none { it.keyLastPlayedTime in times })
    check(games.map { it.keyAddedToLibraryTime }.toSet().size == 2)
    check(games.all { it.keyAddedToLibraryTime in times })
    times[games.first().keyLastPlayedTime] = 456L
    check(games.last().keyLastPlayedTime !in times)
    check(games.map { it.path } == paths)
    check(!areItemsTheSame(games.first(), games.last()))
    check(games.map { it.shortcutId("Same") }.distinct().size == 2)
    check(games.first().shortcutId("A") != games.first().shortcutId("B"))
    setGames(games.reversed() + Game(filename = "hidden.app", isSystemTitle = true))
    check(_games.value.map { it.path } == paths)
    check(GameHelper.cachedGameList.size == 3)
    check(GameHelper.addOnsFor(id) == listOf(update))
    if (cached.isNotEmpty()) {
        check(games.indices.all { games[it] === cached[it] })
        stamp++
        val changed = GameHelper.getGames()
        check(changed.first() === games.first() && changed.last() !== games.last())
        check(areItemsTheSame(changed.last(), games.last()))
        check(changed.last().keyLastPlayedTime == games.last().keyLastPlayedTime)
        check(changed.last().shortcutId("Same") == games.last().shortcutId("Same"))
        check(GameHelper.addOnsFor(id) == listOf(update))
        val entries = GameMetadataCache.loadEntries()
        check(!GameMetadataCache.saveIfChanged(entries.mapValues { it.value.copy() }))
        val updated = entries.getValue(first.path).copy(game = Game(filename = "game.cia"))
        check(GameMetadataCache.saveIfChanged(entries + (first.path to updated)))
    }
    checkRefresh(false)
    checkRefresh(true)
    if (cached.isNotEmpty()) {
        times["old.cia_AddedToLibraryTime"] = 111L
        times["old.cia_LastPlayed"] = 222L
        FileUtil.extra = listOf(CheapDocument(Uri("a/old.cia")))
        val old = GameHelper.getGames().single { it.filename == "old.cia" }
        check(times[old.keyAddedToLibraryTime] == 111L && times[old.keyLastPlayedTime] == 222L)
        times[old.keyLastPlayedTime] = 333L
        GameHelper.getGames()
        check(times[old.keyLastPlayedTime] == 333L)
        fun replaceOld(path: String): Game {
            FileUtil.extra = listOf(CheapDocument(Uri("$path/old.cia")))
            return GameHelper.getGames().single { it.filename == "old.cia" }
        }
        val replacement = replaceOld("b")
        check(replacement.keyLastPlayedTime !in times && times[replacement.keyAddedToLibraryTime] != 111L)
        check(times["old.cia_LastPlayed"] == 222L && times["old.cia_AddedToLibraryTime"] == 111L)
        check(times[replaceOld("a").keyLastPlayedTime] == 333L)

        // Upgrade from Fix3 with A already replaced by B before the first Fix4 scan.
        times.keys.removeAll { it.startsWith("gp.history.") }
        check(replaceOld("c").keyLastPlayedTime !in times)
        check(replaceOld("d").keyLastPlayedTime !in times)
        check(times[old.keyLastPlayedTime] == 333L)

        // Fix3 scanned again after removing A. Only the UUID preferences survived.
        FileUtil.extra = emptyList()
        GameHelper.getGames()
        times.keys.removeAll { it.startsWith("gp.history.") }
        check(replaceOld("e").keyLastPlayedTime !in times)
        check(times["old.cia_LastPlayed"] == 222L && times[old.keyLastPlayedTime] == 333L)

        times["ambiguous.cia_LastPlayed"] = 999L
        FileUtil.extra = listOf("x", "y").map { CheapDocument(Uri("$it/ambiguous.cia")) }
        check(GameHelper.getGames().filter { it.filename == "ambiguous.cia" }.all { it.keyLastPlayedTime !in times })
        FileUtil.extra = listOf(CheapDocument(Uri("z/ambiguous.cia")))
        check(GameHelper.getGames().single { it.filename == "ambiguous.cia" }.keyLastPlayedTime !in times)
    }
    println("PASS " + args.single() + " equality, StateFlow, queued refresh, history, shortcuts, metadata and add-ons")
}
'''


if __name__ == "__main__":
    main(*sys.argv[1:])
