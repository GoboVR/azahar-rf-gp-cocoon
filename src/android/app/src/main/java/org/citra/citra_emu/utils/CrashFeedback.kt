// Licensed under GPLv3 or any later version
package org.citra.citra_emu.utils

import android.app.ActivityManager
import android.content.Context
import android.content.Intent
import android.os.Build
import android.widget.Toast
import androidx.fragment.app.FragmentActivity
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.lifecycleScope
import androidx.preference.PreferenceManager
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import java.io.File
import java.util.Date
import java.util.concurrent.atomic.AtomicBoolean
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.citra.citra_emu.BuildConfig
import org.citra.citra_emu.R
import org.citra.citra_emu.features.settings.model.CitraSettings

internal object CrashFeedback {
    private val sending = AtomicBoolean()
    private val checking = AtomicBoolean()
    private const val MUTE = "muted"
    private const val SEEN = "seen"

    private fun prefs(context: Context) = context.getSharedPreferences("gp_feedback", Context.MODE_PRIVATE)

    private fun prepare(context: Context, file: File) = runCatching {
        val memory = ActivityManager.MemoryInfo()
        context.getSystemService(ActivityManager::class.java)?.getMemoryInfo(memory)
        CrashReport.prepare(file, Build.MODEL, Build.VERSION.SDK_INT, memory.totalMem / 1048576,
            if (BuildConfig.APPLICATION_ID == "io.github.baruabee.azahar.gp") "solo" else "main")
    }.getOrNull()

    fun check(activity: FragmentActivity) {
        if (!DirectoryInitialization.areCitraDirectoriesReady() ||
            PreferenceManager.getDefaultSharedPreferences(activity)
                .getBoolean(CitraSettings.PREF_FIRST_APP_LAUNCH, true) ||
            !checking.compareAndSet(false, true)) return
        val app = activity.applicationContext
        activity.lifecycleScope.launch {
            try {
                val preferences = prefs(app)
                val pending = withContext(Dispatchers.IO) {
                    val file = CrashLogs.reports().firstOrNull() ?: return@withContext null
                    if (preferences.getString(SEEN, "") == file.name) return@withContext null
                    val fresh = System.currentTimeMillis() - file.lastModified() in 0L..86400000L
                    val draft = if (fresh && !preferences.getBoolean(MUTE, false)) prepare(app, file) else null
                    file.name to draft
                } ?: return@launch
                if (!activity.lifecycle.currentState.isAtLeast(Lifecycle.State.RESUMED) ||
                    activity.isFinishing || !activity.hasWindowFocus()) return@launch
                preferences.edit().putString(SEEN, pending.first).apply()
                val draft = pending.second ?: return@launch
                if (!draft.prompt) return@launch
                MaterialAlertDialogBuilder(activity)
                    .setTitle(R.string.gp_feedback_exit)
                    .setMessage(R.string.gp_feedback_ask)
                    .setNegativeButton(R.string.gp_feedback_no, null)
                    .setNeutralButton(R.string.gp_feedback_mute) { _, _ ->
                        preferences.edit().putBoolean(MUTE, true).apply()
                    }
                    .setPositiveButton(R.string.gp_feedback_preview) { _, _ -> preview(activity, draft) }
                    .show()
            } finally {
                checking.set(false)
            }
        }
    }

    fun open(activity: FragmentActivity) {
        val app = activity.applicationContext
        val preferences = prefs(app)
        activity.lifecycleScope.launch {
            val files = withContext(Dispatchers.IO) { CrashLogs.reports() }
            val mute = preferences.getBoolean(MUTE, false)
            val dialog = MaterialAlertDialogBuilder(activity)
                .setTitle(R.string.gp_feedback)
                .setNegativeButton(android.R.string.cancel, null)
                .setNeutralButton(if (mute) R.string.gp_feedback_unmute else R.string.gp_feedback_mute) { _, _ ->
                    preferences.edit().putBoolean(MUTE, !mute).apply()
                }
            if (files.isEmpty()) {
                dialog.setMessage(R.string.gp_feedback_empty)
            } else {
                val labels = files.map { activity.getString(R.string.compat_saved_log, Date(it.lastModified())) }
                dialog.setItems(labels.toTypedArray()) { _, index ->
                    activity.lifecycleScope.launch {
                        val draft = withContext(Dispatchers.IO) { prepare(app, files[index]) }
                        if (draft != null) preview(activity, draft)
                        else Toast.makeText(app, R.string.gp_feedback_empty, Toast.LENGTH_LONG).show()
                    }
                }
            }
            dialog.show()
        }
    }

    private fun preview(activity: FragmentActivity, draft: CrashReport.Draft) {
        val endpoint = BuildConfig.GP_REPORT_URL
        val message = if (draft.sent) activity.getString(R.string.gp_feedback_received)
            else if (endpoint.isBlank()) activity.getString(R.string.gp_feedback_local)
            else activity.getString(R.string.gp_feedback_notice, android.net.Uri.parse(endpoint).host)
        val dialog = MaterialAlertDialogBuilder(activity)
            .setTitle(R.string.gp_feedback_preview)
            .setMessage(message + "\n\n" + org.json.JSONObject(draft.json).toString(2))
            .setNegativeButton(android.R.string.cancel, null)
            .setNeutralButton(R.string.gp_feedback_export) { _, _ ->
                val share = Intent(Intent.ACTION_SEND).setType("text/plain").putExtra(Intent.EXTRA_TEXT, draft.json)
                activity.startActivity(Intent.createChooser(share, activity.getString(R.string.gp_feedback_export)))
            }
        if (!draft.sent && endpoint.isNotBlank()) dialog.setPositiveButton(R.string.gp_feedback_send) { _, _ ->
            val app = activity.applicationContext
            if (!sending.compareAndSet(false, true)) {
                Toast.makeText(app, R.string.gp_feedback_busy, Toast.LENGTH_SHORT).show()
                return@setPositiveButton
            }
            Toast.makeText(app, R.string.gp_feedback_busy, Toast.LENGTH_SHORT).show()
            activity.lifecycleScope.launch {
                try {
                    val result = withContext(Dispatchers.IO) {
                        runCatching { CrashReport.send(endpoint, draft) }.getOrDefault(CrashReport.Result.FAILED)
                    }
                    if (result == CrashReport.Result.SENT) {
                        Toast.makeText(app, R.string.gp_feedback_ok, Toast.LENGTH_LONG).show()
                    } else if (!activity.isFinishing && activity.lifecycle.currentState.isAtLeast(Lifecycle.State.RESUMED)) {
                        val messageId = when (result) {
                            CrashReport.Result.CONFLICT -> R.string.gp_feedback_conflict
                            CrashReport.Result.LIMITED -> R.string.gp_feedback_limited
                            CrashReport.Result.INVALID -> R.string.gp_feedback_invalid
                            else -> R.string.gp_feedback_failed
                        }
                        val failure = MaterialAlertDialogBuilder(activity)
                            .setMessage(messageId)
                            .setNegativeButton(android.R.string.cancel, null)
                        if (result == CrashReport.Result.FAILED) {
                            failure.setPositiveButton(R.string.gp_feedback_preview) { _, _ -> preview(activity, draft) }
                        }
                        failure.show()
                    }
                } finally {
                    sending.set(false)
                }
            }
        }
        dialog.show()
    }
}
