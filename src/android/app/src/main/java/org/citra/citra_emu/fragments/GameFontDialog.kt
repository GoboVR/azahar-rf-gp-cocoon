// Licensed under GPLv3 or any later version
package org.citra.citra_emu.fragments

import org.citra.citra_emu.contracts.locatedIn
import android.app.Dialog
import android.os.Bundle
import android.view.View
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.RadioButton
import android.widget.RadioGroup
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import androidx.activity.result.contract.ActivityResultContracts
import androidx.documentfile.provider.DocumentFile
import androidx.fragment.app.DialogFragment
import androidx.lifecycle.lifecycleScope
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.citra.citra_emu.R
import org.citra.citra_emu.utils.GameFonts
import org.citra.citra_emu.utils.ciaText

class GameFontDialog : DialogFragment() {
    private val titleId get() = requireArguments().getLong("title")
    private lateinit var rows: RadioGroup
    private lateinit var status: TextView
    private var scan: Job? = null
    private var busy = false
    private fun t(zh: String, en: String) = requireContext().ciaText(zh, en)
    private fun note(text: String) = Toast.makeText(requireContext(), text, Toast.LENGTH_LONG).show()

    private val picker = registerForActivityResult(ActivityResultContracts.OpenDocument().locatedIn("font")) { uri ->
        if (uri == null) return@registerForActivityResult
        val context = requireContext()
        val input = EditText(context).apply {
            setSingleLine()
            setText(runCatching { DocumentFile.fromSingleUri(context, uri)?.name }
                .getOrNull()?.substringBeforeLast('.') ?: "Font")
            selectAll()
        }
        MaterialAlertDialogBuilder(context)
            .setTitle(t("给字库命名", "Name this font"))
            .setView(input)
            .setNegativeButton(android.R.string.cancel, null)
            .setPositiveButton(android.R.string.ok) { _, _ ->
                val name = input.text.toString().trim()
                runTask {
                    name.isNotEmpty() && GameFonts.managed().none { it.name == name } &&
                        GameFonts.add(uri, name)
                }
            }.show()
    }

    private fun runTask(close: Boolean = false, work: () -> Boolean) {
        if (busy) return
        busy = true
        scan?.cancel()
        for (i in 0 until rows.childCount) rows.getChildAt(i).isEnabled = false
        status.text = t("正在检查字库…", "Checking font…")
        lifecycleScope.launch {
            val success = withContext(Dispatchers.IO) { runCatching(work).getOrDefault(false) }
            busy = false
            if (dialog == null || !isAdded) return@launch
            if (!success) note(if (close) t("字库不可用或无法保存，请检查文件和目录权限。",
                "Could not validate or save this font. Check file and folder access.")
                else t("操作失败，请检查字库格式、名称和存储权限。", "Check format, name and storage access."))
            if (close && success) {
                note(t("已保存，下次启动游戏生效。", "Saved for the next game launch."))
                dismissAllowingStateLoss()
            } else refresh()
        }
    }

    private fun manage() {
        val packs = GameFonts.managed()
        if (packs.isEmpty()) {
            note(t("暂无导入副本。文件夹字库请在数据目录管理。", "No imported copies. Manage folders in the data directory."))
            return
        }
        MaterialAlertDialogBuilder(requireContext()).setTitle(t("移除导入副本", "Remove imported copy"))
            .setItems(packs.map { it.name }.toTypedArray()) { _, i ->
                val pack = packs[i]
                MaterialAlertDialogBuilder(requireContext()).setTitle(pack.name)
                    .setMessage(t("使用此副本的游戏将改为跟随全局。保留原文件。", "Games using this copy will follow global settings. The original file stays intact."))
                    .setNegativeButton(android.R.string.cancel, null)
                    .setPositiveButton(android.R.string.ok) { _, _ -> runTask { GameFonts.remove(pack.id) } }
                    .show()
            }.show()
    }

    private fun refresh() {
        scan?.cancel()
        val title = titleId
        val current = GameFonts.selection(title)
        val options = listOf(
            GameFonts.Pack("", t("沿用原有游戏设置", "Use existing game settings")),
            GameFonts.Pack("global", t("跟随全局", "Follow global")),
            GameFonts.Pack("system", t("系统原生字库", "System font")),
            GameFonts.Pack("zh", t("GP 内置中文", "GP bundled Chinese")),
            GameFonts.Pack("import", t("全局导入副本", "Shared imported copy"))
        ) + GameFonts.managed()
        fun item(pack: GameFonts.Pack) {
            val region = when (pack.region) {
                2 -> t("简体中文", "Simplified Chinese")
                3 -> t("韩文", "Korean")
                4 -> t("繁体中文", "Traditional Chinese")
                else -> null
            }
            fun applyFont() = runTask(true) { GameFonts.select(title, pack.id) }
            rows.addView(RadioButton(requireContext()).apply {
                id = View.generateViewId()
                text = when {
                    region != null -> "${pack.name} · $region"
                    pack.id.startsWith("pack:") -> pack.name + t(" · 自动", " · Auto")
                    else -> pack.name
                }
                isChecked = pack.id == current
                setOnClickListener {
                    if (region == null) {
                        applyFont()
                    } else {
                        MaterialAlertDialogBuilder(requireContext())
                            .setTitle(pack.name)
                            .setMessage(t("此游戏将固定使用${region}字库，不随主机地区切换。部分字符可能无法显示。",
                                "Use the $region font for this game in all console regions? Some characters may be missing."))
                            .setPositiveButton(android.R.string.ok) { _, _ -> applyFont() }
                            .setNegativeButton(android.R.string.cancel) { _, _ -> refresh() }
                            .setOnCancelListener { refresh() }
                            .show()
                    }
                }
            })
        }
        rows.removeAllViews()
        options.forEach { item(it) }
        status.text = t("正在查找数据目录中的字库…", "Looking for font packs…")
        scan = lifecycleScope.launch {
            val list = withContext(Dispatchers.IO) { runCatching { GameFonts.discover() }.getOrNull() }
            if (!isAdded || dialog == null) return@launch
            list?.forEach { item(it.copy(name = "📁 " + it.name)) }
            status.text = when {
                list == null -> t("数据目录不可读，请检查授权。", "Check data directory access.")
                current.startsWith("dir:") -> t("旧版没有记录字库所在的数据目录，请重新选择。确认前将跟随全局。",
                    "Please reselect this older pack to confirm its directory. Using global settings until then.")
                current.startsWith("pack:") && list.none { it.id == current } &&
                    list.any { it.region != 0 && it.id.substringAfter(':').substringAfter(':') == current } ->
                    t("原选择仅含地区字库。请选定具体地区，否则只在主机地区匹配时生效。",
                        "Choose a region to pin this font. The previous choice only works for matching console regions.")
                (options + list).none { it.id == current } -> t("当前目录找不到上次选择的字库，将跟随全局。",
                    "Pack not found in this directory. Using global settings.")
                else -> t("导入共享字体或在数据目录放置「字库名/sysdata/shared_font.bin」或字库的 nand 文件夹。专属选择优先，重启游戏生效。", "Import a shared font or add a pack with sysdata/shared_font.bin or nand in the data directory. Overrides apply on next launch.")
            }
        }
    }

    override fun onCreateDialog(savedInstanceState: Bundle?): Dialog {
        val c = requireContext()
        val pad = (20 * resources.displayMetrics.density).toInt()
        rows = RadioGroup(c)
        status = TextView(c)
        val box = LinearLayout(c).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, pad / 2, pad, 0)
            addView(rows)
            addView(status)
        }
        return MaterialAlertDialogBuilder(c)
            .setTitle(R.string.gp_game_font)
            .setView(ScrollView(c).apply { addView(box) })
            .setNeutralButton(t("导入字库", "Import"), null)
            .setNegativeButton(t("管理", "Manage"), null)
            .setPositiveButton(android.R.string.cancel, null)
            .create().apply {
                setOnShowListener {
                    getButton(android.content.DialogInterface.BUTTON_NEUTRAL).setOnClickListener { picker.launch(arrayOf("*/*")) }
                    getButton(android.content.DialogInterface.BUTTON_NEGATIVE).setOnClickListener { manage() }
                    refresh()
                }
            }
    }

    override fun onDestroyView() {
        scan?.cancel()
        super.onDestroyView()
    }
}
