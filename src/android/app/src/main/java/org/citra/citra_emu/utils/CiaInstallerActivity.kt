// Licensed under GPLv2 or any later version. See misc/licenses/gplv2.txt.
package org.citra.citra_emu.utils

import org.citra.citra_emu.contracts.locatedIn
import android.graphics.Typeface
import android.net.Uri
import android.os.Bundle
import android.text.format.Formatter
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.*
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import androidx.lifecycle.lifecycleScope
import androidx.work.ExistingWorkPolicy
import androidx.work.OneTimeWorkRequest
import androidx.work.WorkInfo
import androidx.work.WorkManager
import com.google.android.material.button.MaterialButton
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import java.text.DateFormat
import java.util.Date
import kotlinx.coroutines.*

class CiaInstallerActivity : AppCompatActivity() {
    private val prefs by lazy { CiaQueue.prefs(this) }
    private val work by lazy { WorkManager.getInstance(this) }
    private val files = registerForActivityResult(ActivityResultContracts.OpenMultipleDocuments().locatedIn("cia")) {
        if (it.isNotEmpty()) scan(it)
    }
    private val tree = registerForActivityResult(ActivityResultContracts.OpenDocumentTree().locatedIn("cia")) {
        if (it != null) scan(emptyList(), it)
    }
    private var rows = emptyList<CiaItem>()
    private var batch: String? = null
    private var active: WorkInfo? = null
    private var scanJob: Job? = null
    private var loading = false
    private var first = true
    private var current = -1
    private lateinit var heading: TextView
    private lateinit var status: TextView
    private lateinit var progress: ProgressBar
    private lateinit var pick: Button
    private lateinit var folder: Button
    private lateinit var history: Button
    private lateinit var actions: LinearLayout
    private lateinit var list: ListView
    private val adapter = Rows()
    private fun t(zh: String, en: String) = ciaText(zh, en)
    private fun size(n: Long) = Formatter.formatShortFileSize(this, n)
    private fun dp(n: Int) = (n * resources.displayMetrics.density).toInt()
    private fun label(sp: Float) = TextView(this).apply {
        textSize = sp
        setPadding(dp(6), dp(3), dp(6), dp(3))
    }
    private fun LinearLayout.button(title: String, action: () -> Unit): Button =
        MaterialButton(this@CiaInstallerActivity).apply {
            text = title
            textSize = 13f
            isAllCaps = false
            minWidth = 0
            setOnClickListener { action() }
            this@button.addView(this, LinearLayout.LayoutParams(-2, -2).apply {
                marginEnd = dp(6)
            })
        }

    private fun LinearLayout.bar(): LinearLayout {
        val line = LinearLayout(this@CiaInstallerActivity).apply { gravity = Gravity.CENTER_VERTICAL }
        addView(HorizontalScrollView(this@CiaInstallerActivity).apply { addView(line) }, -1, -2)
        return line
    }

    override fun onCreate(state: Bundle?) {
        super.onCreate(state)
        val root = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        setContentView(root)
        ViewCompat.setOnApplyWindowInsetsListener(root) { v, insets ->
            val bars = insets.getInsets(WindowInsetsCompat.Type.systemBars() or
                WindowInsetsCompat.Type.displayCutout())
            v.setPadding(bars.left + dp(12), bars.top + dp(4), bars.right + dp(12), bars.bottom)
            insets
        }
        heading = label(20f).apply {
            setTypeface(typeface, Typeface.BOLD)
            text = t("CIA 安装管理器", "CIA installer")
        }
        root.addView(heading)
        val top = root.bar()
        pick = top.button(t("选择文件", "Files")) { files.launch(arrayOf("*/*")) }
        folder = top.button(t("扫描文件夹", "Scan folder")) { tree.launch(null) }
        history = top.button(t("安装记录", "History")) { showHistory() }
        top.button(t("返回", "Back")) { finish() }
        status = label(14f).apply {
            text = t("选择 CIA、ZCIA 或包含它们的文件夹。确认前不会安装。",
                "Choose CIA or ZCIA files or a folder. Review before installing.")
        }
        root.addView(status)
        progress = ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal).apply {
            visibility = View.GONE
            max = 1000
        }
        root.addView(progress, -1, -2)
        list = ListView(this).apply {
            adapter = this@CiaInstallerActivity.adapter
            setOnItemClickListener { _, _, position, _ ->
                val item = rows[position]
                if (batch == null && !busy() && item.valid) {
                    CiaPlan.select(rows, item, !item.selected)
                    preview()
                }
            }
        }
        root.addView(list, LinearLayout.LayoutParams(-1, 0, 1f))
        actions = root.bar()
        controls()
        work.getWorkInfosForUniqueWorkLiveData(CiaQueue.WORK).observe(this) { jobs ->
            val old = active
            active = jobs.firstOrNull { !it.state.isFinished }
            val id = active?.id?.toString()
            val initial = first
            first = false
            if (!loading && scanJob == null) {
                if (id != null && id != batch) {
                    load(id)
                } else if (batch != null && (old != null || active != null)) {
                    showQueue()
                } else if (initial) {
                    CiaQueue.history(this).firstOrNull()?.let { load(it) }
                }
            }
            controls()
        }
    }

    private fun busy() = first || loading || active != null || scanJob != null

    private fun controls() {
        pick.isEnabled = !busy()
        folder.isEnabled = !busy()
        history.isEnabled = !busy() && CiaQueue.history(this).isNotEmpty()
    }

    private fun showHistory() {
        val ids = CiaQueue.history(this)
        val labels = ids.map { id ->
            val date = DateFormat.getDateTimeInstance().format(Date(prefs.getLong("$id/time", 0)))
            "$date\n" + prefs.getString("$id/summary", t("未完成", "Interrupted"))
        }
        MaterialAlertDialogBuilder(this).setTitle(t("最近 10 批", "Last 10 batches"))
            .setItems(labels.toTypedArray()) { _, i -> load(ids[i]) }.show()
    }

    private fun load(id: String) {
        loading = true
        controls()
        lifecycleScope.launch {
            val loaded = withContext(Dispatchers.IO) { runCatching { CiaQueue.read(this@CiaInstallerActivity, id) }.getOrNull() }
            loading = false
            if (loaded != null) {
                batch = id
                rows = loaded
                showQueue()
            } else {
                status.text = t("无法读取队列，请重新选择文件", "Queue unavailable. Select the files again.")
            }
            controls()
        }
    }

    private fun scan(uris: List<Uri>, directory: Uri? = null) {
        if (busy()) return
        batch = null
        rows = emptyList()
        adapter.notifyDataSetChanged()
        actions.removeAllViews()
        progress.visibility = View.VISIBLE
        progress.isIndeterminate = true
        status.text = t("正在读取文件…", "Reading files…")
        actions.button(t("取消扫描", "Cancel scan")) { scanJob?.cancel() }
        scanJob = lifecycleScope.launch {
            try {
                rows = withContext(Dispatchers.IO) {
                    CiaDocuments.scan(this@CiaInstallerActivity, uris, directory) { dirs, count ->
                        runOnUiThread {
                            if (scanJob != null) status.text = t("已扫描 $dirs 个目录，发现 $count 项",
                                "Scanned $dirs directories · $count items")
                        }
                    }
                }
                preview()
            } catch (_: CancellationException) {
                status.text = t("扫描已取消", "Scan cancelled")
                actions.removeAllViews()
            } catch (_: Exception) {
                status.text = t("无法扫描，请确认文件访问权限", "Cannot scan. Check file access.")
                actions.removeAllViews()
            } finally {
                scanJob = null
                progress.visibility = View.GONE
                controls()
            }
        }
        controls()
    }

    private fun preview() {
        adapter.notifyDataSetChanged()
        actions.tag = null
        actions.removeAllViews()
        val selected = CiaPlan.sequence(rows)
        val n = selected.size
        val total = size(selected.sumOf { it.bytes })
        val valid = rows.count { it.valid }
        val errors = rows.size - valid
        status.text = t("已识别 $valid · 异常 $errors · 选中 $n · 预计 $total",
            "$valid packages · $errors issues · $n selected · ~$total")
        if (valid == 0) return
        actions.button(t("安装 ($n)", "Install ($n)")) { confirm(selected) }.isEnabled = n > 0
        actions.button(t("推荐选择", "Recommended")) { CiaPlan.prepare(rows); preview() }
        actions.button(t("全选", "All")) {
            val titles = HashSet<String>()
            rows.forEach { it.selected = it.valid && titles.add(it.tid) && it.note != "alternatives" }
            preview()
        }
        actions.button(t("反选", "Invert")) {
            val titles = rows.filter { it.selected }.map { it.tid }.toMutableSet()
            rows.forEach { it.selected = it.valid && titles.add(it.tid) && it.note != "alternatives" }
            preview()
        }
        actions.button(t("跳过已安装", "Skip installed")) {
            rows.filter { it.installed != -1 }.forEach { it.selected = false }
            preview()
        }
    }

    private fun confirm(items: List<CiaItem>) {
        if (busy() || items.isEmpty()) return
        val bytes = items.sumOf { it.bytes }
        val free = CiaDocuments.freeSpace()
        val overwrite = items.count { it.installed != -1 }
        val lower = items.count { it.installed > it.version }
        val needed = size(bytes)
        val available = free?.let { size(it) } ?: t("未知", "Unknown")
        val count = items.size
        val dialog = MaterialAlertDialogBuilder(this)
            .setTitle(t("确认安装 $count 项", "Install $count packages?"))
            .setNegativeButton(android.R.string.cancel, null)
        // Replacements reclaim storage after each commit. Only reject here if
        // even the first item cannot fit. The worker rechecks each actual item.
        if (free != null && free < items.first().bytes) {
            val firstSize = size(items.first().bytes)
            dialog.setMessage(t("首项需要约 $firstSize，可用 $available，空间不足。",
                "First package needs about $firstSize, available $available.")).show()
            return
        }
        val warning = if (free != null && free < bytes) {
            t("可用空间低于合计大小，后续项目可能因空间不足而跳过。\n",
                "Free space is below the total. Later items may be skipped.\n")
        } else ""
        val backup = if (items.any { it.installed >= 0 && it.kind in 0..2 }) {
            t("覆盖后旧文件将以 .gp-….bak 保留，占用额外空间。\n",
                "Replaced files are kept as .gp-….bak and use extra storage.\n")
        } else ""
        dialog.setMessage(warning + backup + t("安装包合计 $needed，可用 $available。逐项检查空间。\n覆盖 $overwrite 项，其中降级 $lower 项。\n按本体、更新、DLC 顺序安装。仅安装可信文件，安装期间请勿启动游戏。",
            "Packages total $needed, available $available. Space checked per item.\nOverwrites $overwrite, including $lower downgrades.\nBase games, updates, then DLC. Use trusted files only. Keep games closed until completion."))
            .setPositiveButton(t("开始安装", "Install")) { _, _ -> enqueue(items) }.show()
    }

    private fun enqueue(items: List<CiaItem>) {
        if (busy()) return
        loading = true
        controls()
        actions.removeAllViews()
        status.text = t("准备安装…", "Preparing…")
        lifecycleScope.launch {
            val request = OneTimeWorkRequest.Builder(CiaInstallWorker::class.java)
                .setInputData(androidx.work.Data.Builder()
                    .putString("directory", CiaQueue.journal(this@CiaInstallerActivity)).build())
                .setExpedited(androidx.work.OutOfQuotaPolicy.RUN_AS_NON_EXPEDITED_WORK_REQUEST)
                .build()
            val id = request.id.toString()
            try {
                withContext(Dispatchers.IO) {
                    CiaQueue.save(applicationContext, id, items)
                    work.enqueueUniqueWork(CiaQueue.WORK, ExistingWorkPolicy.KEEP, request).result.get()
                    checkNotNull(work.getWorkInfoById(request.id).get())
                    CiaQueue.remember(applicationContext, id)
                }
                rows = items
                batch = id
                active = withContext(Dispatchers.IO) {
                    work.getWorkInfoById(request.id).get()?.takeUnless { it.state.isFinished }
                }
                showQueue()
            } catch (_: Exception) {
                preview()
                status.text = t("无法创建队列，请检查空间或正在运行的任务", "Cannot enqueue. Check storage and running jobs.")
            } finally {
                loading = false
                controls()
            }
        }
    }

    private fun showQueue() {
        val id = batch ?: return
        val job = active
        val running = job != null
        current = job?.progress?.getInt("position", -1) ?: -1
        val stopped = prefs.getBoolean("$id/cancel", false)
        val committing = prefs.getBoolean("$id/committing", false)
        val stage = job?.progress?.getString("stage")
        progress.visibility = if (running) View.VISIBLE else View.GONE
        if (job != null) {
            val done = job.progress.getLong("done", 0)
            val total = job.progress.getLong("total", 0)
            val rate = job.progress.getLong("bps", 0)
            val seconds = if (rate > 0) "${(total - done) / rate}s" else "–"
            progress.isIndeterminate = total == 0L || stage != "copy"
            if (total > 0) progress.progress = (done.toDouble() / total * 1000).toInt().coerceAtMost(990)
            status.text = when {
                committing -> t("正在提交当前项目，停止只影响后续项目", "Committing. Stop affects remaining items.")
                stopped -> t("正在安全停止…", "Stopping…")
                job.state == WorkInfo.State.ENQUEUED && job.runAttemptCount > 0 ->
                    t("后台任务已暂停，等待重试", "Paused. Waiting to retry.")
                stage == "verify" -> t("正在完成写入，可取消…", "Finishing writes. You can still cancel.")
                stage == "paused" -> t("请先退出游戏，队列等待重试", "Close the game. Waiting to retry.")
                current !in rows.indices -> t("等待后台任务启动…", "Waiting for worker…")
                else -> "${current + 1}/${rows.size}  ${rows[current].name.take(32)}\n" +
                    "${progress.progress / 10}%   ${size(done)} / ${size(total)}   ${size(rate)}/s   ETA $seconds"
            }
        } else {
            status.text = prefs.getString("$id/summary", t("安装中断，可重新扫描未完成项",
                "Interrupted. Rescan unfinished items."))
        }
        adapter.notifyDataSetChanged()
        val mode = "$id/$running/$stopped/$committing"
        if (actions.tag == mode && actions.childCount > 0) return
        actions.tag = mode
        actions.removeAllViews()
        if (running) {
            actions.button(t("后台安装", "Background")) { finish() }
            actions.button(if (committing) t("停止后续项目", "Stop remaining") else t("停止安装", "Stop")) {
                MaterialAlertDialogBuilder(this).setMessage(t("停止队列？正在写入的项目可撤销，已开始提交的项目会完成。已完成项目将保留。",
                    "Stop the queue? An item already committing will finish. Completed items are kept."))
                    .setPositiveButton(t("停止", "Stop")) { _, _ ->
                        lifecycleScope.launch {
                            withContext(NonCancellable + Dispatchers.IO) {
                                CiaQueue.stop(applicationContext, id)
                            }
                            if (batch == id) showQueue()
                        }
                    }.setNegativeButton(android.R.string.cancel, null).show()
            }.isEnabled = !stopped
        } else {
            val retry = rows.filterIndexed { i, _ -> prefs.getString("$id/$i", null) != "ok" }
            actions.button(t("重试未完成项", "Retry unfinished")) {
                scan(retry.map { Uri.parse(it.uri) })
            }.isEnabled = retry.isNotEmpty()
        }
    }

    private fun describe(code: String) = when (code) {
        "installed" -> t("已安装同版本", "Same version installed")
        "downgrade" -> t("降级", "Downgrade")
        "upgrade" -> t("可更新", "Upgrade")
        "alternatives" -> t("同版本 DLC 内容不同，请手动选择", "Different DLC contents. Pick one.")
        "base_failed" -> t("本体安装失败，已跳过关联项", "Skipped after base installation failed.")
        "duplicate" -> t("同版本候选", "Same version candidate")
        "older" -> t("有较新版本", "Newer available")
        "unknown" -> t("旧版本无法读取", "Unreadable previous version")
        "invalid" -> t("无效或损坏", "Invalid package")
        "folder" -> t("目录不可读", "Unreadable folder")
        "read" -> t("文件不可读，请重新授权", "Cannot read. Reselect file.")
        "space" -> t("空间不足", "Insufficient space")
        "directory" -> t("用户目录未就绪", "User directory unavailable")
        "playing" -> t("请先退出游戏", "Close the game first")
        "changed" -> t("内容已变化，请重新扫描", "Changed. Rescan.")
        "encrypted" -> t("加密内容无法读取", "Cannot read encrypted content")
        "ok" -> t("安装成功", "Installed")
        "failed" -> t("安装中断，请重新扫描后重试", "Installation interrupted. Rescan and retry.")
        "memory" -> t("可用内存不足，请关闭其他应用后重试", "Not enough memory. Close other apps and retry.")
        "source_read" -> t("读取 CIA 中断", "CIA read interrupted")
        "stage_write" -> t("写入临时文件失败", "Cannot write temporary files")
        "stage_finish" -> t("临时文件未写完整或关闭失败", "Incomplete write or close failed")
        "stage_missing" -> t("找不到待提交的临时文件", "Staged file missing")
        "stage_open" -> t("无法重新打开临时文件", "Cannot reopen staged file")
        "stage_sync" -> t("临时文件同步失败", "Cannot sync staged file")
        "stage_close" -> t("同步后关闭临时文件失败", "Cannot close synced file")
        "dir_sync" -> t("安装目录同步失败", "Cannot sync installation directory")
        "backup_failed" -> t("无法备份原文件", "Cannot back up original file")
        "publish_failed" -> t("临时文件改名失败", "Cannot rename staged file")
        "integrity" -> t("安装包校验未通过", "Package verification failed")
        "certificate" -> t("证书校验失败", "Certificate verification failed")
        "ticket" -> t("票据无法验证或不适用于当前设备", "Ticket verification failed")
        "metadata_signature" -> t("标题信息签名无效", "Invalid metadata signature")
        "content_signature" -> t("内容签名无效", "Invalid content signature")
        "content_hash" -> t("内容与安装包清单不符", "Content does not match the manifest")
        "write_check" -> t("暂存文件回读失败或内容变化，未替换原文件",
            "Staged data changed or could not be read back. Original files were not replaced.")
        "conflict" -> t("发现旧临时文件或备份，请先核对", "Previous backup or temporary file. Inspect first.")
        "recovery" -> t("恢复未完成，请保留备份", "Recovery pending. Keep backups.")
        "journal" -> t("无法写入恢复记录", "Cannot save recovery information.")
        "legacy" -> t("旧队列，需重新扫描", "Old queue. Rescan.")
        "cancel" -> t("已取消", "Cancelled")
        else -> ""
    }

    private inner class Rows : BaseAdapter() {
        override fun getCount() = rows.size
        override fun getItem(position: Int) = rows[position]
        override fun getItemId(position: Int) = position.toLong()
        override fun getView(position: Int, convert: View?, parent: ViewGroup): View {
            val row = convert as? LinearLayout ?: LinearLayout(this@CiaInstallerActivity).apply {
                gravity = Gravity.CENTER_VERTICAL
                setPadding(0, dp(5), 0, dp(5))
                addView(CheckBox(context).apply { isClickable = false; isFocusable = false })
                addView(label(14f), LinearLayout.LayoutParams(0, -2, 1f))
            }
            val item = rows[position]
            val key = batch
            val check = row.getChildAt(0) as CheckBox
            check.visibility = if (key == null && item.valid) View.VISIBLE else View.GONE
            check.isChecked = item.selected
            val description = row.getChildAt(1) as TextView
            if (!item.valid) {
                description.text = "${item.filename}\n${describe(item.problem)}"
                return row
            }
            val kind = when (item.kind) {
                0 -> t("本体", "Game")
                1 -> t("更新", "Update")
                2 -> "DLC"
                else -> t("其他", "Other")
            }
            val state = if (key == null) describe(item.note) else {
                val value = prefs.getString("$key/$position", "").orEmpty()
                when {
                    value.isNotEmpty() -> describe(value)
                    active == null -> t("未安装", "Skipped")
                    current == position -> t("安装中", "Installing")
                    else -> t("排队中", "Queued")
                }
            }
            val previous = if (item.installed >= 0) "v${item.installed} → " else ""
            val group = if (key == null && (position == 0 || rows[position - 1].group != item.group)) {
                "▸ ${item.name} · ${item.group}\n"
            } else ""
            description.text = "$group$kind  ${previous}v${item.version}  ${size(item.bytes)}  $state\n" +
                "${item.tid}  ${item.filename}"
            return row
        }
    }
}
