// Licensed under GPLv3 or any later version
package org.citra.citra_emu.utils

import android.content.Context
import android.net.Uri
import android.util.AtomicFile
import androidx.documentfile.provider.DocumentFile
import java.io.ByteArrayOutputStream
import java.io.File
import java.util.UUID
import org.citra.citra_emu.CitraApplication
import org.citra.citra_emu.NativeLibrary

object GameFonts {
    private val context get() = CitraApplication.appContext
    private val prefs get() = context.getSharedPreferences("gp_game_fonts", Context.MODE_PRIVATE)
    private fun key(id: Long) = "game:$id"
    fun selection(id: Long): String = prefs.getString(key(id), null).orEmpty()
    fun mode(id: Long): Int = when (val value = selection(id)) {
        "system" -> 0
        "zh" -> 1
        "import" -> 2
        "global" -> 4
        // Old dir: entries have no directory identity. Let the loader warn and
        // fall back rather than binding them to an unrelated same-named folder.
        else -> if (value.startsWith("file:") || value.startsWith("dir:") ||
            value.startsWith("pack:") || value.startsWith("nand:")) 3 else -1
    }

    data class Pack(val id: String, val name: String, val region: Int = 0)

    // Only a user-confirmed NAND choice pins a region. Existing pack: entries
    // still follow the console region with the standard font as fallback.
    private fun packId(id: String) = if (id.startsWith("nand:"))
        id.substringAfter(':').substringAfter(':', "") else id
    private fun prefix(tree: Uri) = "pack:" + UUID.nameUUIDFromBytes(tree.toString().toByteArray()) + ":"
    private fun DocumentFile.child(name: String) = listFiles().firstOrNull {
        it.name.equals(name, ignoreCase = true)
    }

    fun managed(): List<Pack> = prefs.all.mapNotNull { (id, value) ->
        if (id.startsWith("file:") && value is String) Pack(id, value) else null
    }.sortedBy { it.name }

    fun discover(): List<Pack> {
        val tree = PermissionsHandler.citraDirectory
        val dir = checkNotNull(DocumentFile.fromTreeUri(context, tree))
        val scope = prefix(tree)
        check(dir.canRead())
        val excluded = setOf("nand", "sysdata", "sdmc", "config", "cache", "shaders", "log",
            "load", "states", "cheats", "dump", "saves", "screenshots", "textures", "mods")
        val packs = mutableListOf<Pack>()
        for (folder in dir.listFiles()) {
            val name = folder.name ?: continue
            if (name.lowercase() in excluded || !folder.isDirectory) continue
            val children = folder.listFiles()
            val hasFont = children.any { it.name.equals("sysdata", true) &&
                it.child("shared_font.bin")?.isFile == true }
            val nand = children.firstOrNull { it.name.equals("nand", true) && it.isDirectory }
            val regions = nand?.let { archives(it, 0).map { entry -> entry.second }.toSortedSet() }
                .orEmpty()
            val id = scope + name
            if (hasFont || 1 in regions) packs += Pack(id, name)
            for (region in regions) {
                if (region != 1) packs += Pack("nand:$region:$id", name, region)
            }
        }
        return packs.sortedBy { it.name }
    }

    private fun local(id: String): File {
        val uuid = UUID.fromString(id.removePrefix("file:"))
        return File(context.noBackupFilesDir, "gp-fonts/$uuid.bin")
    }

    private fun bytes(uri: Uri, max: Int): ByteArray? {
        val stream = context.contentResolver.openInputStream(uri) ?: return null
        return stream.use {
            val output = ByteArrayOutputStream()
            val buffer = ByteArray(32768)
            while (true) {
                val n = it.read(buffer)
                if (n < 0) break
                if (n == 0 || n > max - output.size()) return null
                output.write(buffer, 0, n)
            }
            output.toByteArray()
        }
    }

    @Synchronized
    fun add(uri: Uri, name: String): Boolean {
        val data = bytes(uri, FontArchive.MAX) ?: return false
        if (!NativeLibrary.validateSharedFont(data)) return false
        val id = "file:" + UUID.randomUUID()
        val target = AtomicFile(local(id))
        val out = target.startWrite()
        try {
            out.write(data)
            target.finishWrite(out)
        } catch (e: Exception) {
            target.failWrite(out)
            throw e
        }
        if (!target.baseFile.isFile || target.baseFile.length() != data.size.toLong() ||
            !prefs.edit().putString(id, name.trim().take(80)).commit()) {
            target.delete()
            return false
        }
        return true
    }

    @Synchronized
    fun remove(id: String): Boolean {
        if (!id.startsWith("file:") || !prefs.contains(id)) return false
        val edit = prefs.edit().remove(id)
        prefs.all.forEach { (k, v) -> if (k.startsWith("game:") && v == id) edit.putString(k, "global") }
        if (!edit.commit()) return false
        AtomicFile(local(id)).delete()
        return true
    }

    fun select(title: Long, id: String): Boolean {
        if (title == 0L) return false
        // Probe using the same bounded reader and native validator as a launch.
        // Auto packs need a usable standard fallback. Pinned choices probe only their own region.
        val valid = when (id) {
            "", "global", "system", "zh" -> true
            "import" -> SharedFont.read(context, true)?.let { NativeLibrary.validateSharedFont(it) } == true
            else -> load(id, 1) != null
        }
        if (!valid) return false
        return synchronized(this) {
            if (id.startsWith("file:") && !prefs.contains(id)) return false
            val pack = packId(id)
            if (pack.startsWith("pack:") && !pack.startsWith(prefix(PermissionsHandler.citraDirectory)))
                return false
            prefs.edit().putString(key(title), id).commit()
        }
    }

    private fun archives(nand: DocumentFile, region: Int, pinned: Boolean = false) = sequence {
        val roots = listOf(nand) + nand.listFiles().filter {
            it.name?.matches(Regex("[a-fA-F0-9]{32}")) == true
        }.take(4)
        val indices = when {
            region == 0 -> listOf(1, 2, 3, 4)
            pinned -> listOf(region)
            else -> listOf(region, 1).distinct()
        }
        for (base in roots) {
            val titles = base.child("title")?.child("0004009b") ?: continue
            for (index in indices) {
                val folder = (0x14002 + (index - 1) * 256).toString(16).padStart(8, '0')
                val content = titles.child(folder)?.child("content") ?: continue
                val apps = content.listFiles().filter { it.isFile && it.name?.endsWith(".app", true) == true }
                for (app in apps.sortedByDescending { it.name }.take(4)) {
                    yield(app.uri to index)
                }
            }
        }
    }

    private fun nand(pack: DocumentFile, region: Int, pinned: Boolean = false): ByteArray? {
        val nand = pack.child("nand") ?: return null
        for ((uri, index) in archives(nand, region, pinned)) {
            val data = bytes(uri, 8 * 1024 * 1024) ?: continue
            val font = FontArchive.extract(data, index) ?: continue
            if (NativeLibrary.validateSharedFont(font)) return font
        }
        return null
    }

    fun read(title: Long, region: Int): ByteArray? = load(selection(title), region)

    private fun load(id: String, region: Int): ByteArray? = try {
        when {
            id.startsWith("file:") -> synchronized(this) {
                val f = local(id)
                if (f.length() in 1L..FontArchive.MAX.toLong())
                    f.readBytes().takeIf { NativeLibrary.validateSharedFont(it) } else null
            }
            id.startsWith("pack:") || id.startsWith("nand:") -> PermissionsHandler.citraDirectory.let { tree ->
                val pack = packId(id)
                val scope = prefix(tree)
                if (!pack.startsWith(scope)) return@let null
                val name = pack.removePrefix(scope)
                if (name.isBlank() || name == "." || name == ".." || '/' in name ||
                    name.equals("nand", true) || name.equals("sysdata", true))
                    return@let null
                val folder = DocumentFile.fromTreeUri(context, tree)?.findFile(name) ?: return@let null
                if (id.startsWith("nand:")) {
                    val fixed = id.substringAfter(':').substringBefore(':').toIntOrNull()
                    if (fixed == null || fixed !in 2..4) return@let null
                    return@let nand(folder, fixed, pinned = true)
                }
                val uri = folder.child("sysdata")?.child("shared_font.bin")?.uri
                val raw = uri?.let { bytes(it, FontArchive.MAX) }
                if (raw != null && NativeLibrary.validateSharedFont(raw)) raw else nand(folder, region)
            }
            else -> null
        }
    } catch (_: Exception) {
        null
    } catch (_: OutOfMemoryError) {
        null
    }
}
