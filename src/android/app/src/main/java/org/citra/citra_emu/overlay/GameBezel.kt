// Licensed under GPLv3 or any later version
package org.citra.citra_emu.overlay

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.net.Uri
import android.view.View
import android.widget.EditText
import android.widget.ImageView
import android.widget.SeekBar
import android.widget.Toast
import androidx.fragment.app.Fragment
import androidx.lifecycle.lifecycleScope
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import java.io.File
import java.lang.ref.WeakReference
import java.security.MessageDigest
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import org.citra.citra_emu.NativeLibrary
import org.citra.citra_emu.R
import org.citra.citra_emu.features.settings.model.CitraSettings
import org.citra.citra_emu.features.settings.model.IntSetting
import org.citra.citra_emu.model.Game
import org.citra.citra_emu.utils.ciaText

internal class GameBezel(
    fragment: Fragment,
    private val image: ImageView,
    game: Game,
    private val pick: (String) -> Unit
) {
    companion object {
        private var active = WeakReference<GameBezel>(null)
        // BitmapFactory cannot be interrupted in the middle of a decode.
        private val imageIo = Mutex()
        fun layoutChanged() { active.get()?.refresh() }
    }
    private val context = image.context
    private val scope = fragment.viewLifecycleOwner.lifecycleScope
    private val prefs = context.getSharedPreferences("gp_bezels", Context.MODE_PRIVATE)
    private val vertical get() = NativeLibrary.isPortraitMode()
    private val option get() = CitraSettings.activeSettings.get(
        if (vertical) IntSetting.PORTRAIT_SCREEN_LAYOUT else IntSetting.SCREEN_LAYOUT
    )
    private val layout get() = BezelFiles.layout(vertical, option)
    private val custom get() = if (vertical) option == 1 else option == 5
    private val id = if (game.titleId != 0L) "%016X".format(game.titleId) else
        MessageDigest.getInstance("SHA-256").digest(game.path.toByteArray()).take(12)
            .joinToString("") { "%02x".format(it) }
    private val name = File(game.filename).nameWithoutExtension
    private val enabled get() = prefs.getBoolean("enabled", true)
    private val key get() = "$layout/$id"
    private val opacity get() = prefs.getInt("alpha:$layout", 100).coerceIn(0, 100)
    private val automatic get() = prefs.getBoolean("ini:$key", true)
    private var draw: Job? = null
    private var importing: Job? = null
    private var applied = false
    private var current: File? = null
    private var lastLayout = ""
    private var lastImage = ""
    private var closed = false

    private fun t(zh: String, en: String) = context.ciaText(zh, en)
    private fun note(text: String) = Toast.makeText(context, text, Toast.LENGTH_LONG).show()
    private fun target(): BezelFiles.Target {
        val base = context.getExternalFilesDir(null) ?: context.filesDir
        return BezelFiles.Target(File(base, "overlay/$layout"), id, name)
    }

    init {
        active.get()?.close()
        active = WeakReference(this)
        image.addOnLayoutChangeListener { _, _, _, _, _, _, _, _, _ ->
            if (!closed && layout != lastLayout) refresh()
        }
    }

    private fun place(rects: IntArray?) {
        if (active.get() !== this || (!applied && rects == null)) return
        NativeLibrary.setBezelLayout(vertical, rects)
        applied = rects != null
        if (NativeLibrary.isRunning()) NativeLibrary.updateFramebuffer(vertical)
    }

    private fun hide() {
        image.setImageDrawable(null)
        image.visibility = View.GONE
        current = null
        lastImage = ""
        place(null)
    }

    fun close() {
        closed = true
        draw?.cancel()
        importing?.cancel()
        hide()
        if (active.get() === this) active.clear()
    }

    private fun bounds(file: File): BitmapFactory.Options {
        require(file.length() in 1..(32L * 1024 * 1024))
        val opts = BitmapFactory.Options().apply { inJustDecodeBounds = true }
        BitmapFactory.decodeFile(file.path, opts)
        require(opts.outMimeType == "image/png" && opts.outWidth in 1..16384 && opts.outHeight in 1..16384)
        return opts
    }

    private fun decode(file: File, info: BitmapFactory.Options): Bitmap {
        val budget = (Runtime.getRuntime().maxMemory() / 64).coerceIn(512000L, 4194304L)
        val opts = BitmapFactory.Options().apply {
            inSampleSize = BezelFiles.sample(info.outWidth, info.outHeight, budget)
            inScaled = false
            inPreferredConfig = Bitmap.Config.ARGB_8888
        }
        return checkNotNull(BitmapFactory.decodeFile(file.path, opts))
    }

    fun refresh() {
        if (closed || active.get() !== this) return
        draw?.cancel()
        val requested = layout
        if (requested != lastLayout || !enabled) hide()
        lastLayout = requested
        if (!enabled) return
        val files = target()
        val preferred = prefs.getString(key, null)
        val portrait = vertical
        val useIni = automatic && custom
        val previous = lastImage
        draw = scope.launch {
            val result = withContext(Dispatchers.IO) {
                imageIo.withLock {
                    ensureActive()
                    runCatching {
                        val selected = files.select(preferred) ?: return@runCatching null
                        val info = bounds(selected)
                        val ini = BezelFiles.sidecar(selected, "ini")
                        val coords = if (useIni && ini.isFile && ini.length() in 1..65536)
                            BezelFiles.coordinates(ini.readText(), portrait, info.outWidth, info.outHeight)
                        else null
                        val fingerprint = "${selected.path}:${selected.lastModified()}:${selected.length()}"
                        val bitmap = if (fingerprint == previous) null else decode(selected, info)
                        Triple(fingerprint, bitmap, selected to coords)
                    }.getOrNull()
                }
            }
            if (closed || active.get() !== this@GameBezel || requested != layout) return@launch
            if (result == null) {
                hide()
                return@launch
            }
            current = result.third.first
            lastImage = result.first
            result.second?.let { image.setImageBitmap(it) }
            image.alpha = opacity / 100f
            image.visibility = View.VISIBLE
            image.parent?.requestTransparentRegion(image)
            place(result.third.second)
        }
    }

    private fun select(value: String?) {
        prefs.edit().putBoolean("enabled", true).putString(key, value).apply()
        refresh()
    }

    fun show() {
        val list = mutableListOf<String>()
        val actions = mutableListOf<() -> Unit>()
        fun action(label: String, work: () -> Unit) {
            list.add(label)
            actions.add(work)
        }
        action(if (enabled) t("隐藏遮罩", "Hide bezel") else t("显示遮罩", "Show bezel")) {
            prefs.edit().putBoolean("enabled", !enabled).apply()
            refresh()
        }
        action(t("设置布局默认 PNG（保留游戏选择）", "Set layout PNG (keep game choice)")) { pick("$key|default") }
        action(t("当前游戏的 PNG", "Set PNG for this game")) { pick("$key|game") }
        action(t("使用布局默认遮罩", "Use layout default")) { select("default") }
        action(t("自动匹配游戏、分组或默认遮罩", "Auto match game, group or default")) { select(null) }
        action(t("选择或新建分组", "Choose or add group")) { groups() }
        action(t("不透明度 ", "Opacity ") + "$opacity%") { adjustOpacity() }
        action(t("导入当前图片的布局 INI", "Import layout INI for current image")) {
            when {
                current == null -> note(t("请先显示一张遮罩。", "Display a bezel first."))
                !custom -> note(t("请先切换到自定义屏幕布局。", "Switch to custom screen layout first."))
                else -> pick("$key|ini:" + current!!.relativeTo(target().dir).invariantSeparatorsPath)
            }
        }
        action(if (automatic) t("关闭临时布局", "Disable temporary layout")
               else t("启用临时布局", "Enable temporary layout")) {
            prefs.edit().putBoolean("ini:$key", !automatic).apply()
            refresh()
        }
        val label = current?.relativeTo(target().dir)?.invariantSeparatorsPath ?: "—"
        MaterialAlertDialogBuilder(context).setTitle(context.getString(R.string.gp_bezel) + " · $layout\n$label")
            .setItems(list.toTypedArray()) { _, index -> actions[index]() }
            .setNegativeButton(android.R.string.cancel, null).show()
    }

    private fun adjustOpacity() {
        val forLayout = layout
        val slider = SeekBar(context).apply { max = 100; progress = opacity }
        val dialog = MaterialAlertDialogBuilder(context)
            .setTitle(t("不透明度 ", "Opacity ") + "$opacity%").setView(slider)
            .setPositiveButton(android.R.string.ok) { _, _ ->
                prefs.edit().putInt("alpha:$forLayout", slider.progress).apply()
            }.setNegativeButton(android.R.string.cancel, null).create()
        slider.setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
            override fun onProgressChanged(bar: SeekBar, value: Int, user: Boolean) {
                image.alpha = value / 100f
                dialog.setTitle(t("不透明度 ", "Opacity ") + "$value%")
            }
            override fun onStartTrackingTouch(bar: SeekBar) = Unit
            override fun onStopTrackingTouch(bar: SeekBar) = Unit
        })
        dialog.setOnDismissListener { image.alpha = opacity / 100f }
        dialog.show()
    }

    private fun groups() {
        val files = target()
        val original = key
        scope.launch {
            val groups = withContext(Dispatchers.IO) { files.groups().map { it.nameWithoutExtension } }
            if (closed || original != key) return@launch
            val options = groups + t("＋ 新建分组，导入 PNG", "＋ New group from PNG")
            MaterialAlertDialogBuilder(context).setTitle(t("多款游戏可选同一分组", "Share a group across games"))
                .setItems(options.toTypedArray()) { _, index ->
                    if (index < groups.size) {
                        select("group:" + groups[index])
                    } else {
                        val input = EditText(context).apply { setSingleLine() }
                        MaterialAlertDialogBuilder(context).setTitle(t("分组名称", "Group name")).setView(input)
                            .setPositiveButton(android.R.string.ok) { _, _ ->
                                val group = input.text.toString().trim()
                                if (BezelFiles.safe(group) && group.length <= 48 && groups.none { it.equals(group, true) })
                                    pick("$key|group:$group")
                                else note(t("名称无效或已存在。", "Invalid or duplicate name."))
                            }.setNegativeButton(android.R.string.cancel, null).show()
                    }
                }.show()
        }
    }

    fun importFile(request: String, uri: Uri) {
        if (request.substringBefore('|') != key) {
            note(t("游戏或布局已改变，请重新选择。", "Game or layout changed. Choose again."))
            return
        }
        val files = target()
        val portrait = vertical
        val original = key
        val type = request.substringAfter('|')
        val isIni = type.startsWith("ini:")
        val png = when {
            type == "game" -> files.game
            type == "default" -> files.default
            type.startsWith("group:") -> files.group(type.substringAfter(':'))
            isIni -> File(files.dir, type.substringAfter(':'))
            else -> return
        }
        if (importing?.isActive == true) return
        if (!isIni && BezelFiles.sidecar(png, "ini").isFile) {
            MaterialAlertDialogBuilder(context)
                .setTitle(t("新图片沿用原布局吗？", "Keep the old layout?"))
                .setMessage(t("如果透明窗口位置变了，建议备份旧 INI 并停用。使用这张图片的游戏都会生效。",
                    "Back up and detach the old INI if the openings moved. This applies to all games using this PNG."))
                .setPositiveButton(t("备份并停用", "Back up")) { _, _ ->
                    publish(original, type, uri, png, portrait, reuse = false)
                }
                .setNeutralButton(t("沿用", "Keep")) { _, _ ->
                    publish(original, type, uri, png, portrait, reuse = true)
                }
                .setNegativeButton(android.R.string.cancel, null).show()
            return
        }
        publish(original, type, uri, png, portrait, reuse = false)
    }

    private fun publish(original: String, type: String, uri: Uri, png: File, portrait: Boolean, reuse: Boolean) {
        if (closed || original != key || importing?.isActive == true) return
        val files = target()
        val isIni = type.startsWith("ini:")
        val dest = if (isIni) BezelFiles.sidecar(png, "ini") else png
        importing = scope.launch {
            var backup: File? = null
            val ok = withContext(Dispatchers.IO) {
                imageIo.withLock {
                    ensureActive()
                    runCatching {
                        require(dest.canonicalFile.toPath().startsWith(files.dir.canonicalFile.toPath()))
                        val parent = checkNotNull(dest.parentFile)
                        check(parent.isDirectory || parent.mkdirs())
                        val temp = File.createTempFile(".new-", ".tmp", parent)
                        try {
                            checkNotNull(context.contentResolver.openInputStream(uri)).use {
                                BezelFiles.copyLimited(it, temp, if (isIni) 65536 else 32 * 1024 * 1024)
                            }
                            if (isIni) {
                                val size = bounds(png)
                                require(BezelFiles.coordinates(temp.readText(), portrait, size.outWidth, size.outHeight) != null)
                            } else {
                                decode(temp, bounds(temp)).recycle()
                            }
                            ensureActive()
                            if (isIni) {
                                android.system.Os.rename(temp.path, dest.path)
                            } else {
                                backup = BezelFiles.publishPng(png, reuse) {
                                    android.system.Os.rename(temp.path, dest.path)
                                }
                            }
                        } finally {
                            temp.delete()
                        }
                    }.isSuccess
                }
            }
            if (closed || original != key) return@launch
            if (!ok) {
                note(t("导入失败，请检查 PNG 或 INI 的格式和尺寸。", "Check PNG or INI format and dimensions."))
                return@launch
            }
            if (!isIni) lastImage = ""
            when {
                isIni -> {
                    prefs.edit().putBoolean("ini:$key", true).apply()
                    refresh()
                }
                type == "game" -> select(null)
                type == "default" -> refresh()
                type.startsWith("group:") -> select(type)
            }
            val message = if (type == "default")
                t("布局默认图已更新，保留本游戏的选择。", "Layout image updated. Game selection preserved.")
            else t("已应用遮罩设置", "Bezel applied")
            note(backup?.let { message + "\n" + t("旧布局备份 ", "Old layout backup ") + it.name } ?: message)
        }
    }
}
