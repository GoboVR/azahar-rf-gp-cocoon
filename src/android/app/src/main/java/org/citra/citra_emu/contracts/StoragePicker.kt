// Licensed under GPLv2 or any later version
package org.citra.citra_emu.contracts

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.provider.DocumentsContract
import androidx.activity.result.contract.ActivityResultContract
import org.citra.citra_emu.CitraApplication
import org.citra.citra_emu.utils.GameFolders
import org.citra.citra_emu.utils.PermissionsHandler

private const val EXTERNAL = "com.android.externalstorage.documents"

// Only the external storage provider has volume:path IDs. Other providers' IDs are opaque.
private fun folder(uri: Uri): Uri? {
    val authority = uri.authority ?: return null
    if (DocumentsContract.isTreeUri(uri)) {
        return DocumentsContract.buildDocumentUri(authority, DocumentsContract.getTreeDocumentId(uri))
    }
    if (authority != EXTERNAL) return null
    val id = DocumentsContract.getDocumentId(uri)
    if (!id.contains(':')) return null
    val parent = id.substringBeforeLast('/', id.substringBefore(':') + ":")
    return DocumentsContract.buildDocumentUri(authority, parent)
}

internal fun <I, O> ActivityResultContract<I, O>.locatedIn(purpose: String) =
    object : ActivityResultContract<I, O>() {
        private fun prefs(context: Context) =
            context.getSharedPreferences("picker_folders", Context.MODE_PRIVATE)

        override fun createIntent(context: Context, input: I): Intent {
            val intent = this@locatedIn.createIntent(context, input)
            if (intent.hasExtra(DocumentsContract.EXTRA_INITIAL_URI)) return intent
            val writing = intent.action == Intent.ACTION_CREATE_DOCUMENT
            // A removed SD card or revoked tree must not prevent launching the system picker.
            runCatching {
                val grants = context.contentResolver.persistedUriPermissions
                    .filter { it.isReadPermission && (!writing || it.isWritePermission) }
                    .mapNotNull { grant ->
                        if (DocumentsContract.isTreeUri(grant.uri)) folder(grant.uri) else null
                    }
                val last = prefs(context).getString(purpose, null)?.let(Uri::parse)
                val initial = sequence {
                    if (last != null) yield(last)
                    if (purpose == "games" || purpose == "cia") {
                        for (game in GameFolders.folders.asReversed()) folder(game)?.let { yield(it) }
                    }
                    folder(PermissionsHandler.citraDirectory)?.let { yield(it) }
                }.firstOrNull { candidate ->
                    grants.any { root ->
                        root == candidate || (root.authority == EXTERNAL && candidate.authority == EXTERNAL &&
                            covers(DocumentsContract.getDocumentId(root), DocumentsContract.getDocumentId(candidate)))
                    }
                }
                if (initial != null) intent.putExtra(DocumentsContract.EXTRA_INITIAL_URI, initial)
            }
            return intent
        }

        override fun parseResult(resultCode: Int, intent: Intent?): O {
            val result = this@locatedIn.parseResult(resultCode, intent)
            if (resultCode == Activity.RESULT_OK && intent != null) {
                runCatching {
                    val selected = intent.data ?: intent.clipData?.getItemAt(0)?.uri
                    selected?.let(::folder)?.let {
                        prefs(CitraApplication.appContext).edit().putString(purpose, it.toString()).apply()
                    }
                }
            }
            return result
        }
    }

private fun covers(root: String, child: String): Boolean {
    val prefix = if (root.endsWith(':') || root.endsWith('/')) root else "$root/"
    return child.startsWith(prefix) && child.split('/').none { it == ".." || it == "." }
}
