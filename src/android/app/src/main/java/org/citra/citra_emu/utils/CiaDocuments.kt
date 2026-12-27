// Licensed under GPLv2 or any later version. See misc/licenses/gplv2.txt.
package org.citra.citra_emu.utils

import android.content.Context
import android.content.Intent
import android.net.Uri
import android.os.ParcelFileDescriptor
import android.os.SystemClock
import android.provider.DocumentsContract
import android.provider.DocumentsContract.Document
import org.citra.citra_emu.CitraApplication
import org.citra.citra_emu.NativeLibrary
import java.io.File
import java.util.concurrent.CancellationException
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import org.json.JSONArray

internal fun Context.ciaText(zh: String, en: String) =
    if (resources.configuration.locales[0].language == "zh") zh else en

internal object CiaDocuments {
    // Native content readers may reopen their sources during gameplay. Keep each
    // grant alive until run returns, even when a second launch cancels the first.
    fun <T> withExternalContent(uris: List<Uri>, run: (Array<String>) -> T): T {
        if (BuildUtil.isGooglePlayBuild) return run(uris.map { it.toString() }.toTypedArray())
        val resolver = CitraApplication.appContext.contentResolver
        val files = mutableListOf<ParcelFileDescriptor>()
        try {
            for (uri in uris) {
                try {
                    resolver.openFileDescriptor(uri, "r")?.let { files.add(it) }
                } catch (_: Exception) {
                    Log.warning("[CIA] Skipping unavailable add-on")
                }
            }
            return run(Array(files.size) { "fd://${files[it].fd}" })
        } finally {
            files.forEach { runCatching { it.close() } }
        }
    }

    // Keep the descriptor alive for the entire native call. A tree URI is not a filesystem path.
    fun <T> open(context: Context, uri: Uri, read: (String) -> T): T {
        if (BuildUtil.isGooglePlayBuild) return read(uri.toString())
        return requireNotNull(context.contentResolver.openFileDescriptor(uri, "r")).use { fd ->
            require(fd.statSize > 0) { "Document must be seekable" }
            // Reopening /proc/self/fd can fail on FUSE even for a readable SAF grant.
            // IOFile duplicates the granted descriptor for the duration of the native call.
            read("fd://${fd.fd}")
        }
    }

    private data class Folder(val id: String, val prefix: String)

    suspend fun scan(
        context: Context,
        files: List<Uri>,
        tree: Uri?,
        progress: (Int, Int) -> Unit
    ): List<CiaItem> {
        val resolver = context.contentResolver
        val coroutine = currentCoroutineContext()
        val result = mutableListOf<CiaItem>()
        val seen = HashSet<Uri>()
        var folders = 0
        var nextUpdate = 0L
        fun update() {
            val now = SystemClock.elapsedRealtime()
            if (now >= nextUpdate) {
                nextUpdate = now + 150
                progress(folders, result.size)
            }
        }
        fun inspect(uri: Uri, name: String) {
            coroutine.ensureActive()
            if (!CiaPlan.accepts(name) || !seen.add(uri)) return
            try {
                val info = open(context, uri) { NativeLibrary.inspectCia(it) }
                result += CiaItem(uri.toString(), name, info, if (info.isBlank()) "invalid" else "")
            } catch (e: CancellationException) {
                throw e
            } catch (_: Exception) {
                result += CiaItem(uri.toString(), name, "", "read")
            }
            update()
        }

        for (uri in if (tree != null) listOf(tree) else files) {
            coroutine.ensureActive()
            // Some providers only allow temporary grants. Reopening is checked by the worker.
            runCatching {
                resolver.takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION)
            }
            if (tree == null) {
                val name = runCatching { FileUtil.getFilename(uri) }.getOrNull()
                if (name.isNullOrBlank()) {
                    result += CiaItem(uri.toString(), uri.lastPathSegment.orEmpty(), "", "read")
                } else {
                    inspect(uri, name)
                }
            }
        }
        if (tree != null) {
            val columns = arrayOf(Document.COLUMN_DOCUMENT_ID, Document.COLUMN_DISPLAY_NAME,
                Document.COLUMN_MIME_TYPE)
            val root = Folder(DocumentsContract.getTreeDocumentId(tree), "")
            CiaPlan.walk(root, { it.id }, { coroutine.ensureActive() }) { folder, add ->
                folders++
                update()
                try {
                    val children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, folder.id)
                    requireNotNull(resolver.query(children, columns, null, null, null)).use { cursor ->
                        while (cursor.moveToNext()) {
                            coroutine.ensureActive()
                            val id = cursor.getString(0) ?: continue
                            val name = folder.prefix + (cursor.getString(1) ?: id.substringAfterLast('/'))
                            if (cursor.getString(2) == Document.MIME_TYPE_DIR) {
                                add(Folder(id, "$name/"))
                            } else if (CiaPlan.accepts(name)) {
                                inspect(DocumentsContract.buildDocumentUriUsingTree(tree, id), name)
                            }
                        }
                    }
                } catch (e: CancellationException) {
                    throw e
                } catch (_: Exception) {
                    result += CiaItem("", folder.prefix.ifBlank { "/" }, "", "folder")
                }
            }
        }
        return CiaPlan.prepare(result)
    }

    fun freeSpace(): Long? = runCatching {
        if (BuildUtil.isGooglePlayBuild) null else File(NativeLibrary.getUserDirectory())
            .takeIf { it.isDirectory }?.usableSpace
    }.getOrNull()
}

// WorkManager receives only a request ID. Large batches stay in the private app directory.
internal object CiaQueue {
    const val WORK = "installCiaWork"
    // Serialize directory changes with the whole batch, not just individual writes.
    val directoryLock = java.util.concurrent.locks.ReentrantReadWriteLock()

    // Never block the UI behind a whole batch. The native gate also protects
    // game startup and recovery when a different Android screen is active.
    fun exclusive(action: () -> Boolean): Boolean {
        val lock = directoryLock.writeLock()
        if (!lock.tryLock()) return false
        return try {
            action()
        } finally {
            lock.unlock()
        }
    }

    fun journal(context: Context, directory: Uri = PermissionsHandler.citraDirectory): String {
        val root = directory.toString().toByteArray()
        val key = java.security.MessageDigest.getInstance("SHA-256").digest(root)
            .joinToString("") { "%02x".format(it.toInt() and 255) }
        return File(context.noBackupFilesDir, "cia-$key.txn").absolutePath
    }

    // One cutoff shared by the Stop action and native publication callback.
    @Synchronized
    fun enterCommit(context: Context, id: String): Boolean {
        val state = prefs(context)
        if (state.getBoolean("$id/cancel", false)) return false
        state.edit().putBoolean("$id/committing", true).apply()
        return true
    }

    @Synchronized
    fun stop(context: Context, id: String) {
        prefs(context).edit().putBoolean("$id/cancel", true).commit()
    }

    fun prefs(context: Context) = context.getSharedPreferences("cia_queue", Context.MODE_PRIVATE)
    private fun file(context: Context, id: String) = File(context.noBackupFilesDir, "cia-$id.json")
    fun save(context: Context, id: String, items: List<CiaItem>) {
        val array = JSONArray()
        items.forEach { array.put(JSONArray().put(it.uri).put(it.filename).put(it.info)) }
        file(context, id).outputStream().use {
            it.write(array.toString().toByteArray())
            it.fd.sync()
        }
    }

    fun read(context: Context, id: String): List<CiaItem> {
        val array = JSONArray(file(context, id).readText())
        return List(array.length()) { i ->
            val row = array.getJSONArray(i)
            CiaItem(row.getString(0), row.getString(1), row.getString(2))
        }
    }

    fun remember(context: Context, id: String) {
        val prefs = prefs(context)
        val ids = listOf(id) + history(context).filterNot { it == id }
        val changes = prefs.edit().putString("history", ids.take(10).joinToString(","))
        for (old in ids.drop(10)) {
            file(context, old).delete()
            prefs.all.keys.filter { it.startsWith("$old/") }.forEach { changes.remove(it) }
        }
        changes.putLong("$id/time", System.currentTimeMillis()).commit()
    }

    fun history(context: Context) =
        prefs(context).getString("history", "").orEmpty().split(",").filter { it.isNotEmpty() }
}
