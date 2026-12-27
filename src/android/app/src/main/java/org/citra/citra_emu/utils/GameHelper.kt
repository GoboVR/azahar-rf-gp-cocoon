// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

package org.citra.citra_emu.utils

import android.content.Context
import android.content.Intent
import android.content.SharedPreferences
import android.net.Uri
import android.os.SystemClock
import androidx.core.net.toUri
import androidx.core.os.BundleCompat
import androidx.preference.PreferenceManager
import java.io.File
import org.citra.citra_emu.CitraApplication
import org.citra.citra_emu.NativeLibrary
import org.citra.citra_emu.model.CheapDocument
import org.citra.citra_emu.model.Game
import org.citra.citra_emu.model.GameInfo

object GameHelper {
    const val KEY_GAMES = "Games"

    private const val UPDATE_TITLES_REL_PATH =
        "sdmc/Nintendo 3DS/00000000000000000000000000000000/" +
            "00000000000000000000000000000000/title/0004000e"

    // Since the game val in GetGame is tied to the JNI we need to cache the game list in order to use it elsewhere
    @Volatile
    var cachedGameList: List<Game> = emptyList()

    private val scanLock = Any()

    fun getGames(): List<Game> = synchronized(scanLock) {
        val startMs = SystemClock.elapsedRealtime()
        val games = mutableListOf<Game>()
        val context = CitraApplication.appContext

        val previousCache = GameMetadataCache.loadEntries(context)
        val nextCache = LinkedHashMap<String, GameMetadataCache.Entry>()
        val updateStamps = collectInstalledUpdateStamps()
        val userRawRoot = DirectoryInitialization.userRootRawDir()

        var cacheHits = 0
        var parsedCount = 0

        fun readGame(
            key: String,
            uri: Uri,
            filename: String,
            size: Long,
            lastModified: Long,
            mediaType: Game.MediaType,
            installed: Boolean
        ): Game {
            val existing = previousCache[key]
            if (existing != null && GameMetadataCache.canReuse(
                    entry = existing,
                    size = size,
                    lastModified = lastModified,
                    updateStamp = updateStampFor(existing.game.titleId, updateStamps),
                    expectedFilename = filename,
                    expectedInstalled = installed,
                    expectedUriString = if (installed) null else uri.toString(),
                    isGooglePlayBuild = BuildUtil.isGooglePlayBuild
                )
            ) {
                cacheHits++
                nextCache[key] = existing
                return existing.game
            }

            parsedCount++
            val game = getGame(uri, installed, mediaType, filename)
            if (game.valid && size > 0L && lastModified > 0L) {
                nextCache[key] = GameMetadataCache.Entry(
                    key, size, lastModified, updateStampFor(game.titleId, updateStamps), game
                )
            }
            return game
        }

        // scanLibrary already deduplicates overlapping folders by document. Different
        // files can share a title ID, including translations and alternate builds.
        scanLibrary { doc, docKey ->
            val game = readGame(
                docKey, doc.uri, doc.filename, doc.size, doc.lastModified,
                Game.MediaType.GAME_CARD, installed = false
            )
            if (game.valid || doc.extension !in CiaPlan.extensions) games.add(game)
            game.valid
        }

        NativeLibrary.getInstalledGamePaths().forEach { installed ->
            val key = "installed:${installed.mediaType.value}:${installed.path}"
            val rawFile = when {
                installed.path.startsWith("/") && File(installed.path).isFile -> {
                    File(installed.path)
                }

                userRawRoot != null -> File(userRawRoot, installed.path.removePrefix("/"))

                else -> null
            }
            val isRawFile = rawFile != null && rawFile.isFile
            val size = if (isRawFile) rawFile.length() else -1L
            val lastModified = if (isRawFile) rawFile.lastModified() else -1L
            val filename = installed.path.substringAfterLast('/')
            games.add(
                readGame(
                    key, Uri.parse(installed.path), filename, size, lastModified,
                    installed.mediaType, installed = true
                )
            )
        }

        updateHistory(games, PreferenceManager.getDefaultSharedPreferences(context))
        val removedCount = (previousCache.keys - nextCache.keys).size
        GameMetadataCache.saveIfChanged(nextCache, context)

        val elapsedMs = SystemClock.elapsedRealtime() - startMs
        Log.info(
            "[GameHelper] Library scan: ${games.size} games " +
                "($cacheHits cached, $parsedCount parsed, $removedCount removed) in $elapsedMs ms"
        )
        return games
    }

    private fun updateStampFor(titleId: Long, updateStamps: Map<Long, Long>): Long {
        if (titleId == 0L) return 0L
        return updateStamps[titleId and 0xFFFFFFFFL] ?: 0L
    }

    /**
     * Collects a lightweight per-title fingerprint of installed game updates (`title/0004000e`)
     * so installing, updating, or removing a patch automatically invalidates that title's cached
     * icon/title metadata.
     */
    private fun collectInstalledUpdateStamps(): Map<Long, Long> {
        val root = DirectoryInitialization.userRootRawDir() ?: return emptyMap()
        val updatesDir = File(root, UPDATE_TITLES_REL_PATH)
        val children = updatesDir.listFiles() ?: return emptyMap()
        val stamps = HashMap<Long, Long>(children.size)
        for (titleDir in children) {
            if (!titleDir.isDirectory) continue
            val tidLow = titleDir.name.toLongOrNull(16) ?: continue
            val contentDir = File(titleDir, "content")
            val contentFiles = contentDir.listFiles() ?: continue
            var stamp = 17L
            for (f in contentFiles) {
                if (!f.isFile) continue
                stamp = stamp * 31L + f.name.hashCode()
                stamp = stamp * 31L + f.length()
                stamp = stamp * 31L + f.lastModified()
            }
            stamps[tidLow] = stamp
        }
        return stamps
    }

    // Keep document URIs, never fd:// strings. The core rechecks the manifest and
    // chooses between installed content and the available versions at launch.
    private var indexedFolders: List<Uri>? = null
    private var addOns: Map<Long, List<Uri>> = emptyMap()

    @Synchronized
    internal fun addOnsFor(titleId: Long): List<Uri> {
        if (titleId ushr 32 != 0x00040000L) return emptyList()
        // Shortcuts and external intents can bypass the games screen entirely.
        if (indexedFolders != GameFolders.folders) scanLibrary(null)
        return addOns[titleId].orEmpty()
    }

    @Synchronized
    private fun scanLibrary(onGame: ((CheapDocument, String) -> Boolean)?) {
        val folders = GameFolders.folders
        val found = mutableSetOf<String>()
        val content = mutableMapOf<Long, MutableList<Uri>>()
        fun visit(folder: Uri, depth: Int) {
            for (doc in FileUtil.listFiles(folder)) {
                if (doc.filename.startsWith(".")) continue
                if (doc.isDirectory) {
                    if (depth > 1) visit(doc.uri, depth - 1)
                    continue
                }
                val extension = doc.filename.substringAfterLast('.', "").lowercase()
                val cia = extension in CiaPlan.extensions
                if (!cia && (onGame == null || extension !in Game.extensions)) continue
                val key = GameFolders.identify(doc.uri)
                if (!found.add(key)) continue
                if (onGame?.invoke(doc, key) == true || !cia) continue
                val info = try {
                    CiaDocuments.open(CitraApplication.appContext, doc.uri) { NativeLibrary.inspectCia(it) }
                } catch (_: Exception) {
                    continue
                }
                val id = CiaItem(doc.uri.toString(), doc.filename, info).addOnProgramId ?: continue
                content.getOrPut(id) { mutableListOf() }.add(doc.uri)
            }
        }
        folders.forEach { visit(it, 3) }
        indexedFolders = folders
        addOns = content
    }

    private fun updateHistory(games: List<Game>, prefs: SharedPreferences) {
        val added = games.filter { it.valid && !prefs.contains(it.keyAddedToLibraryTime) }
        if (added.isEmpty()) return

        // Fix3 already migrated by path, but left no filename ledger. An evicted file's
        // UUID cannot identify its old name. Never restart filename import on those profiles.
        val migration = "gp.history.importFilenames"
        val editor = prefs.edit()
        val importNames = if (prefs.contains(migration)) {
            prefs.getBoolean(migration, false)
        } else {
            val pathKey = Regex("[0-9a-f]{8}-(?:[0-9a-f]{4}-){3}[0-9a-f]{12}_AddedToLibraryTime")
            prefs.all.keys.none { pathKey.matches(it) }.also { editor.putBoolean(migration, it) }
        }

        fun marker(name: String) = "gp.history.migrated.$name"
        fun hasLegacy(name: String) =
            prefs.contains("${name}_AddedToLibraryTime") || prefs.contains("${name}_LastPlayed")
        val counts = if (importNames) games.groupingBy { it.filename }.eachCount() else emptyMap()
        val now = System.currentTimeMillis()
        for (game in added) {
            val name = game.filename
            val unused = importNames && hasLegacy(name) && !prefs.contains(marker(name))
            // Even an ambiguous match consumes the legacy entry. Never guess again on a later scan.
            if (unused) editor.putBoolean(marker(name), true)
            val inherit = unused && counts[name] == 1
            val addedTime = if (inherit) prefs.getLong("${name}_AddedToLibraryTime", now) else now
            editor.putLong(game.keyAddedToLibraryTime, addedTime)
            val oldPlayed = "${name}_LastPlayed"
            if (inherit && prefs.contains(oldPlayed) && !prefs.contains(game.keyLastPlayedTime)) {
                editor.putLong(game.keyLastPlayedTime, prefs.getLong(oldPlayed, 0L))
            }
        }
        editor.apply()
    }

    private fun getGame(
        uri: Uri,
        isInstalled: Boolean,
        mediaType: Game.MediaType,
        knownFilename: String? = null
    ): Game {
        val filePath = uri.toString()
        var nativePath: String? = null
        var gameInfo: GameInfo?
        if (BuildUtil.isGooglePlayBuild || FileUtil.isNativePath(filePath) ||
            filePath.startsWith("!")
        ) {
            gameInfo = GameInfo(filePath)
        } else {
            nativePath = if (uri.scheme == "fd") {
                uri.toString()
            } else {
                "!" + NativeLibrary.getNativePath(uri)
            }
            gameInfo = GameInfo(nativePath)
        }

        val valid = gameInfo.isValid()
        if (!valid) {
            gameInfo = null
        }

        val isEncrypted = gameInfo?.isEncrypted() == true
        val resolvedFilename = knownFilename ?: if (FileUtil.isNativePath(filePath)) {
            CitraApplication.documentsTree.getFilename(filePath)
        } else {
            FileUtil.getFilename(Uri.parse(filePath))
        }

        return Game(
            valid,
            (
                gameInfo?.getTitle() ?: resolvedFilename
                ).replace("[\\t\\n\\r]+".toRegex(), " "),
            filePath.replace("\n", " "),
            // TODO: This next line can be deduplicated but I don't want to right now -OS
            if (BuildUtil.isGooglePlayBuild || FileUtil.isNativePath(filePath) ||
                filePath.startsWith("!")
            ) {
                filePath
            } else {
                nativePath!!
            },
            gameInfo?.getTitleID() ?: 0,
            mediaType,
            gameInfo?.getCompany() ?: "",
            if (isEncrypted) {
                Game.REGION_ENCRYPTED
            } else {
                gameInfo?.getRegions()
                    ?: ""
            },
            isInstalled,
            gameInfo?.isSystemTitle() ?: false,
            gameInfo?.getIsVisibleSystemTitle() ?: false,
            gameInfo?.getIsInsertable() ?: false,
            gameInfo?.getIcon(),
            gameInfo?.getFileType() ?: "",
            gameInfo?.getFileType()?.contains("(Z)") ?: false,
            resolvedFilename
        )
    }

    fun getGameFromIntent(context: Context, intent: Intent): Game? {
        val parcelable = try {
            intent.extras?.let { BundleCompat.getParcelable(it, "game", Game::class.java) }
        } catch (e: Exception) {
            Log.error("[GameHelper] Failed to retrieve game data: ${e.message}")
            null
        }
        if (parcelable != null) return parcelable

        val uri = getLaunchUri(intent) ?: return null
        return try {
            if (BuildUtil.isGooglePlayBuild || uri.toString().startsWith("!")) {
                getGame(
                    uri,
                    isInstalled = false,
                    mediaType = Game.MediaType.GAME_CARD
                )
            } else {
                context.contentResolver.openFileDescriptor(uri, "r")?.use { fd ->
                    getGame(
                        "fd://${fd.fd}".toUri(),
                        isInstalled = false,
                        mediaType = Game.MediaType.GAME_CARD
                    )
                }
            }
        } catch (e: Exception) {
            Log.error("[GameHelper] Failed to resolve game from intent: ${e.message}")
            null
        }
    }

    fun getLaunchUri(intent: Intent): Uri? = try {
        val game = intent.extras?.let { extras ->
            BundleCompat.getParcelable(extras, "game", Game::class.java)
        }
        if (game != null) {
            game.launchIntent.data
        } else {
            intent.data ?: intent.getStringExtra("SelectedGame")?.toUri()
        }
    } catch (e: Exception) {
        Log.error("[GameHelper] Failed to parse URI from intent: ${e.message}")
        null
    }
}
