// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

package org.citra.citra_emu.adapters

import android.content.Context
import android.content.Intent
import android.content.SharedPreferences
import android.content.pm.ShortcutInfo
import android.content.pm.ShortcutManager
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.drawable.BitmapDrawable
import android.graphics.drawable.Icon
import android.net.Uri
import android.os.SystemClock
import android.text.TextUtils
import android.view.LayoutInflater
import android.view.View
import android.view.ViewGroup
import android.widget.ImageView
import android.widget.PopupMenu
import android.widget.TextView
import android.widget.Toast
import androidx.activity.result.ActivityResultLauncher
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.edit
import androidx.core.graphics.scale
import androidx.core.net.toUri
import androidx.documentfile.provider.DocumentFile
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.findViewTreeLifecycleOwner
import androidx.lifecycle.lifecycleScope
import androidx.navigation.findNavController
import androidx.preference.PreferenceManager
import androidx.recyclerview.widget.AsyncDifferConfig
import androidx.recyclerview.widget.DiffUtil
import androidx.recyclerview.widget.ListAdapter
import androidx.recyclerview.widget.RecyclerView
import com.google.android.material.bottomsheet.BottomSheetBehavior
import com.google.android.material.bottomsheet.BottomSheetDialog
import com.google.android.material.button.MaterialButton
import com.google.android.material.color.MaterialColors
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.citra.citra_emu.CitraApplication
import org.citra.citra_emu.HomeNavigationDirections
import org.citra.citra_emu.NativeLibrary
import org.citra.citra_emu.utils.StateCards
import org.citra.citra_emu.utils.showMaterial
import org.citra.citra_emu.R
import org.citra.citra_emu.adapters.GameAdapter.GameViewHolder
import org.citra.citra_emu.databinding.CardGameBinding
import org.citra.citra_emu.databinding.DialogShortcutBinding
import org.citra.citra_emu.features.cheats.ui.CheatsFragmentDirections
import org.citra.citra_emu.fragments.ModsFragmentDirections
import org.citra.citra_emu.features.settings.ui.SettingsActivity
import org.citra.citra_emu.features.settings.utils.SettingsFile
import org.citra.citra_emu.fragments.IndeterminateProgressDialogFragment
import org.citra.citra_emu.model.Game
import org.citra.citra_emu.utils.BuildUtil
import org.citra.citra_emu.utils.CiaQueue
import org.citra.citra_emu.utils.ciaText
import org.citra.citra_emu.utils.BundledMods
import org.citra.citra_emu.utils.FileUtil
import org.citra.citra_emu.utils.GameIconUtils
import org.citra.citra_emu.utils.Log
import org.citra.citra_emu.viewmodel.GamesViewModel

class GameAdapter(
    private val activity: AppCompatActivity,
    private val inflater: LayoutInflater,
    private val openImageLauncher: ActivityResultLauncher<String>?,
    private val onRequestCompressOrDecompress: (
        (inputPath: String, suggestedName: String, shouldCompress: Boolean) -> Unit
    )? = null
) : ListAdapter<Game, GameViewHolder>(AsyncDifferConfig.Builder(DiffCallback()).build()),
    View.OnClickListener,
    View.OnLongClickListener {
    private var lastClickTime = 0L
    private var pendingCheck: Job? = null
    private var imagePath: String? = null
    private var dialogShortcutBinding: DialogShortcutBinding? = null

    private val preferences: SharedPreferences
        get() = PreferenceManager.getDefaultSharedPreferences(CitraApplication.appContext)

    fun handleShortcutImageResult(uri: Uri?) {
        val path = uri?.toString()
        if (path != null) {
            imagePath = path
            dialogShortcutBinding!!.imageScaleSwitch.isEnabled = imagePath != null
            refreshShortcutDialogIcon()
        }
    }

    override fun onCreateViewHolder(parent: ViewGroup, viewType: Int): GameViewHolder {
        // Create a new view.
        val binding = CardGameBinding.inflate(LayoutInflater.from(parent.context), parent, false)
        binding.cardGame.setOnClickListener(this)
        binding.cardGame.setOnLongClickListener(this)

        // Use that view to create a ViewHolder.
        return GameViewHolder(binding)
    }

    override fun onBindViewHolder(holder: GameViewHolder, position: Int) {
        holder.bind(currentList[position])
    }

    override fun getItemCount(): Int = currentList.size

    /**
     * Launches the game that was clicked on.
     *
     * @param view The card representing the game the user wants to play.
     */
    override fun onClick(view: View) {
        // Double-click prevention, using threshold of 1000 ms
        if (SystemClock.elapsedRealtime() - lastClickTime < 1000) {
            return
        }
        lastClickTime = SystemClock.elapsedRealtime()

        withAvailableGame(view) { holder ->
            val game = holder.game
            preferences.edit().putLong(game.keyLastPlayedTime, System.currentTimeMillis()).apply()
            view.findNavController().navigate(HomeNavigationDirections.actionGlobalEmulationActivity(game))
        }
    }

    override fun onLongClick(view: View): Boolean {
        withAvailableGame(view) { holder ->
            if (!holder.game.valid) {
                MaterialAlertDialogBuilder(view.context)
                    .setTitle(R.string.properties)
                    .setMessage(R.string.properties_not_loaded)
                    .setPositiveButton(android.R.string.ok, null)
                    .show()
            } else {
                showAboutGameDialog(view.context, holder.game, holder, view)
            }
        }
        return true
    }

    private fun withAvailableGame(view: View, action: (GameViewHolder) -> Unit) {
        val holder = view.tag as GameViewHolder
        val game = holder.game
        val path = game.path
        pendingCheck?.cancel()
        if (game.isInstalled) {
            action(holder)
            return
        }
        val owner = view.findViewTreeLifecycleOwner() ?: activity
        pendingCheck = owner.lifecycleScope.launch {
            val available = withContext(Dispatchers.IO) { gameExists(path) }
            // The card may have been recycled while a document provider was responding.
            if (!owner.lifecycle.currentState.isAtLeast(Lifecycle.State.RESUMED) ||
                !view.isAttachedToWindow || holder.bindingAdapterPosition == RecyclerView.NO_POSITION ||
                holder.game !== game || game.path != path
            ) return@launch
            if (available) {
                action(holder)
            } else {
                Log.error("[GameAdapter] ROM file no longer accessible")
                Toast.makeText(view.context, R.string.loader_error_file_not_found, Toast.LENGTH_LONG).show()
                ViewModelProvider(activity)[GamesViewModel::class.java].reloadGames(true)
            }
        }
    }

    private fun gameExists(path: String): Boolean {
        val pathUri = path.toUri()
        return try {
            when {
                path.startsWith("!/") -> java.io.File(path.substring(1)).isFile
                FileUtil.isNativePath(path) -> java.io.File(path).isFile
                pathUri.scheme == "file" -> pathUri.path?.let { java.io.File(it).isFile } == true
                pathUri.scheme == "content" -> {
                    DocumentFile.fromSingleUri(CitraApplication.appContext, pathUri)?.exists() == true ||
                        (!BuildUtil.isGooglePlayBuild &&
                            NativeLibrary.nativeFileExists(NativeLibrary.getNativePath(pathUri)))
                }
                else -> path.isNotBlank() // Leave virtual launch paths to the loader.
            }
        } catch (_: SecurityException) {
            false
        }
    }

    inner class GameViewHolder(val binding: CardGameBinding) :
        RecyclerView.ViewHolder(binding.root) {
        lateinit var game: Game

        init {
            binding.cardGame.tag = this
        }

        fun bind(game: Game) {
            this.game = game

            binding.imageGameScreen.scaleType = ImageView.ScaleType.CENTER_CROP
            GameIconUtils.loadGameIcon(activity, game, binding.imageGameScreen)

            binding.textCompany.visibility = if (game.company.isEmpty()) {
                View.GONE
            } else {
                View.VISIBLE
            }
            binding.textGameRegion.visibility = if (game.regions.isEmpty()) {
                View.GONE
            } else {
                View.VISIBLE
            }

            binding.textGameTitle.text = if (game.fileType == "unknown") {
                CitraApplication.appContext.getString(R.string.invalid_rom)
            } else {
                game.title
            }
            binding.textCompany.text = game.company
            binding.textGameRegion.text = translateRegions(game.regions)
            binding.imageCartridge.visibility =
                if (preferences.getString("insertedCartridge", "") != game.path) {
                    View.GONE
                } else {
                    View.VISIBLE
                }

            val mods = if (game.titleId != 0L) {
                BundledMods.modsFor(activity, game.titleId)
            } else {
                emptyList()
            }
            val has60 = mods.any { !it.addon && it.fps == 60 }
            val has120 = mods.any { !it.addon && it.fps == 120 }
            binding.badgeMod120.visibility = if (has120) View.VISIBLE else View.GONE
            binding.badgeMod60.visibility = if (has60) View.VISIBLE else View.GONE
            binding.layoutModBadges.visibility = if (has60 || has120) View.VISIBLE else View.GONE

            binding.cardContents.setBackgroundColor(
                MaterialColors.getColor(
                    binding.cardContents,
                    R.attr.colorSurface
                )
            )

            binding.textGameTitle.postDelayed(
                {
                    binding.textGameTitle.ellipsize = TextUtils.TruncateAt.MARQUEE
                    binding.textGameTitle.isSelected = true

                    binding.textCompany.ellipsize = TextUtils.TruncateAt.MARQUEE
                    binding.textCompany.isSelected = true

                    binding.textGameRegion.ellipsize = TextUtils.TruncateAt.MARQUEE
                    binding.textGameRegion.isSelected = true
                },
                3000
            )
        }
    }

    private data class GameDirectories(
        val gameDir: String,
        val saveDir: String,
        val modsDir: String,
        val texturesDir: String,
        val appDir: String,
        val dlcDir: String,
        val updatesDir: String,
        val extraDir: String
    )
    private fun getGameDirectories(game: Game): GameDirectories {
        val basePath =
            "sdmc/Nintendo 3DS/00000000000000000000000000000000/00000000000000000000000000000000"
        return GameDirectories(
            gameDir = game.path.substringBeforeLast("/"),
            saveDir =
                basePath +
                    "/title/${String.format(
                        "%016x",
                        game.titleId
                    ).lowercase().substring(
                        0,
                        8
                    )}/${String.format(
                        "%016x",
                        game.titleId
                    ).lowercase().substring(8)}/data/00000001",
            modsDir = "load/mods/${String.format("%016X", game.titleId)}",
            texturesDir = "load/textures/${String.format("%016X", game.titleId)}",
            appDir = game.path.substringBeforeLast("/").split("/").filter {
                it.isNotEmpty()
            }.joinToString("/"),
            dlcDir =
                basePath +
                    "/title/0004008c/${String.format(
                        "%016x",
                        game.titleId
                    ).lowercase().substring(8)}/content",
            updatesDir =
                basePath +
                    "/title/0004000e/${String.format(
                        "%016x",
                        game.titleId
                    ).lowercase().substring(8)}/content",
            extraDir =
                basePath +
                    "/extdata/00000000/${String.format(
                        "%016X",
                        game.titleId
                    ).substring(8, 14).padStart(8, '0')}"
        )
    }

    private fun showOpenContextMenu(view: View, game: Game) {
        val dirs = getGameDirectories(game)

        val popup = PopupMenu(view.context, view).apply {
            menuInflater.inflate(R.menu.game_context_menu_open, menu)
            listOf(
                R.id.game_context_open_app to dirs.appDir,
                R.id.game_context_open_save_dir to dirs.saveDir,
                R.id.game_context_open_updates to dirs.updatesDir,
                R.id.game_context_open_dlc to dirs.dlcDir,
                R.id.game_context_open_extra to dirs.extraDir
            ).forEach { (id, dir) ->
                menu.findItem(id)?.isEnabled =
                    CitraApplication.documentsTree.folderUriHelper(dir)?.let {
                        DocumentFile.fromTreeUri(view.context, it)?.exists()
                    } ?: false
            }
        }

        popup.menu.showMaterial(view.context, view.context.getString(R.string.gp_game_folders)) { menuItem ->
            val intent = Intent(Intent.ACTION_VIEW)
                .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                .setType("*/*")

            val uri = when (menuItem.itemId) {
                R.id.game_context_open_app -> CitraApplication.documentsTree.folderUriHelper(
                    dirs.appDir
                )

                R.id.game_context_open_save_dir -> CitraApplication.documentsTree.folderUriHelper(
                    dirs.saveDir
                )

                R.id.game_context_open_updates -> CitraApplication.documentsTree.folderUriHelper(
                    dirs.updatesDir
                )

                R.id.game_context_open_dlc -> CitraApplication.documentsTree.folderUriHelper(
                    dirs.dlcDir
                )

                R.id.game_context_open_extra -> CitraApplication.documentsTree.folderUriHelper(
                    dirs.extraDir
                )

                R.id.game_context_open_textures -> CitraApplication.documentsTree.folderUriHelper(
                    dirs.texturesDir,
                    true
                )

                R.id.game_context_open_mods -> CitraApplication.documentsTree.folderUriHelper(
                    dirs.modsDir,
                    true
                )

                else -> null
            }

            uri?.let {
                intent.data = it
                view.context.startActivity(intent)
                true
            } ?: false
        }

    }

    private fun showUninstallContextMenu(
        view: View,
        game: Game,
        bottomSheetDialog: BottomSheetDialog
    ) {
        val dirs = getGameDirectories(game)
        val popup = PopupMenu(view.context, view).apply {
            menuInflater.inflate(R.menu.game_context_menu_uninstall, menu)
            listOf(
                R.id.game_context_uninstall to dirs.gameDir,
                R.id.game_context_uninstall_dlc to dirs.dlcDir,
                R.id.game_context_uninstall_updates to dirs.updatesDir
            ).forEach { (id, dir) ->
                menu.findItem(id)?.isEnabled =
                    CitraApplication.documentsTree.folderUriHelper(dir)?.let {
                        DocumentFile.fromTreeUri(view.context, it)?.exists()
                    } ?: false
            }
        }

        val titleId = game.titleId
        val dlcTitleId = titleId or 0x8C00000000L
        val updateTitleId = titleId or 0xE00000000L

        popup.menu.showMaterial(view.context, view.context.getString(R.string.uninstall_cia)) { menuItem ->
            val uninstallAction: () -> Unit = {
                val removed = CiaQueue.exclusive {
                    when (menuItem.itemId) {
                        R.id.game_context_uninstall ->
                            NativeLibrary.uninstallTitle(titleId, game.mediaType)
                        R.id.game_context_uninstall_dlc ->
                            NativeLibrary.uninstallTitle(dlcTitleId, Game.MediaType.SDMC)
                        R.id.game_context_uninstall_updates ->
                            NativeLibrary.uninstallTitle(updateTitleId, Game.MediaType.SDMC)
                        else -> false
                    }
                }
                activity.runOnUiThread {
                    if (!removed) {
                        Toast.makeText(activity, activity.ciaText(
                            "卸载未完成。请先结束游戏、安装或目录迁移，检查恢复提示和存储权限。",
                            "Uninstall failed. Close games, finish installs or migration, and check recovery and storage."
                        ), Toast.LENGTH_LONG).show()
                    }
                    ViewModelProvider(activity)[GamesViewModel::class.java].reloadGames(true)
                    if (removed) bottomSheetDialog.dismiss()
                }
            }

            if (menuItem.itemId in
                listOf(
                    R.id.game_context_uninstall,
                    R.id.game_context_uninstall_dlc,
                    R.id.game_context_uninstall_updates
                )
            ) {
                IndeterminateProgressDialogFragment.newInstance(
                    R.string.uninstalling,
                    false,
                    uninstallAction
                )
                    .show(activity.supportFragmentManager, IndeterminateProgressDialogFragment.TAG)
                true
            } else {
                false
            }
        }

    }

    private fun translateRegions(regionsString: String): String {
        val regions = regionsString.split("|")

        var final = ""

        regions.forEach {
            var res: Int = -1

            when (it) {
                "Japan" -> res = R.string.japan

                "North America" -> res = R.string.north_america

                "Europe" -> res = R.string.europe

                "Australia" -> res = R.string.australia

                "China" -> res = R.string.china

                "Korea" -> res = R.string.korea

                "Taiwan" -> res = R.string.taiwan

                "Region free" -> res = R.string.region_free

                "Invalid region" -> res = R.string.invalid_region

                Game.REGION_ENCRYPTED -> res = R.string.gp_encrypted_metadata

                "" -> res = R.string.invalid_region

                else -> {
                    Log.error("[GameAdapter] Unrecognized region string \"$it\"")
                    res = R.string.region_get_error
                }
            }

            final += CitraApplication.appContext.getString(res) + "|"
        }

        final = final
            .dropLast(1) // Remove trailing seperator
            .replace("|", ", ")

        return final
    }

    private fun showAboutGameDialog(
        context: Context,
        game: Game,
        holder: GameViewHolder,
        view: View
    ) {
        val bottomSheetView = inflater.inflate(R.layout.dialog_about_game, null)

        val bottomSheetDialog = BottomSheetDialog(context)
        bottomSheetDialog.setContentView(bottomSheetView)

        val insertable = game.isInsertable
        val inserted = insertable && (preferences.getString("insertedCartridge", "") == game.path)

        bottomSheetView.findViewById<TextView>(R.id.about_game_title).text = game.title
        bottomSheetView.findViewById<TextView>(R.id.about_game_company).text = game.company
        bottomSheetView.findViewById<TextView>(R.id.about_game_region).text =
            context.getString(R.string.game_context_region) + " " + translateRegions(game.regions)
        bottomSheetView.findViewById<TextView>(R.id.about_game_id).text =
            context.getString(R.string.game_context_id) + " " + String.format("%016X", game.titleId)
        bottomSheetView.findViewById<TextView>(R.id.about_game_filename).text =
            context.getString(R.string.game_context_file) + " " + game.filename
        bottomSheetView.findViewById<TextView>(R.id.about_game_filetype).text =
            context.getString(R.string.game_context_type) + " " + game.fileType

        val insertButton = bottomSheetView.findViewById<MaterialButton>(
            R.id.insert_cartridge_button
        )
        insertButton.text =
            if (inserted) {
                context.getString(R.string.game_context_eject)
            } else {
                context.getString(R.string.game_context_insert)
            }
        insertButton.visibility = if (insertable) View.VISIBLE else View.GONE
        insertButton.setOnClickListener {
            if (inserted) {
                preferences.edit().putString("insertedCartridge", "").apply()
            } else {
                preferences.edit().putString("insertedCartridge", game.path).apply()
            }
            bottomSheetDialog.dismiss()
            notifyItemRangeChanged(0, currentList.size)
        }

        GameIconUtils.loadGameIcon(activity, game, bottomSheetView.findViewById(R.id.game_icon))

        bottomSheetView.findViewById<MaterialButton>(R.id.about_game_play).setOnClickListener {
            bottomSheetDialog.dismiss()
            val action = HomeNavigationDirections.actionGlobalEmulationActivity(game)
            view.findNavController().navigate(action)
        }

        var statePicker: androidx.appcompat.app.AlertDialog? = null
        bottomSheetDialog.setOnDismissListener { statePicker?.dismiss() }
        val loadStateButton = bottomSheetView.findViewById<MaterialButton>(R.id.load_state)
        loadStateButton.setOnClickListener {
            loadStateButton.isEnabled = false
            activity.lifecycleScope.launch {
                val all = try {
                    withContext(Dispatchers.IO) {
                        NativeLibrary.getSavestateInfoForTitle(game.titleId).orEmpty()
                    }
                } finally {
                    loadStateButton.isEnabled = true
                }
                if (!bottomSheetDialog.isShowing || !view.isAttachedToWindow) return@launch
                if (all.isEmpty()) {
                    Toast.makeText(context, R.string.no_savestates, Toast.LENGTH_SHORT).show()
                    return@launch
                }
                statePicker = StateCards(context, game.titleId, all).show(
                    onDismiss = { statePicker = null }
                ) { _, request, state ->
                    val token = state?.token ?: return@show false
                    if (!bottomSheetDialog.isShowing || !view.isAttachedToWindow) return@show false
                    preferences.edit()
                        .putLong(game.keyLastPlayedTime, System.currentTimeMillis())
                        .apply()
                    bottomSheetDialog.dismiss()
                    val action = HomeNavigationDirections.actionGlobalEmulationActivity(game, request, token)
                    view.findNavController().navigate(action)
                    true
                }
            }
        }

        bottomSheetView.findViewById<TextView>(R.id.about_game_playtime).text =
            buildString {
                val playTimeSeconds = NativeLibrary.playTimeManagerGetPlayTime(game.titleId)

                val hours = playTimeSeconds / 3600
                val minutes = (playTimeSeconds % 3600) / 60
                val seconds = playTimeSeconds % 60

                val readablePlayTime = when {
                    hours > 0 -> "${hours}h ${minutes}m ${seconds}s"
                    minutes > 0 -> "${minutes}m ${seconds}s"
                    else -> "${seconds}s"
                }

                append(
                    context.getString(R.string.game_context_playtime) +
                        " " +
                        readablePlayTime
                )
            }

        bottomSheetView.findViewById<MaterialButton>(R.id.game_shortcut).setOnClickListener {
            val preferences = PreferenceManager.getDefaultSharedPreferences(context)

            // Default to false for zoomed in shortcut icons
            preferences.edit {
                putBoolean(
                    "shouldStretchIcon",
                    false
                )
            }

            dialogShortcutBinding = DialogShortcutBinding.inflate(activity.layoutInflater)

            dialogShortcutBinding!!.shortcutNameInput.setText(game.title)
            GameIconUtils.loadGameIcon(activity, game, dialogShortcutBinding!!.shortcutIcon)

            dialogShortcutBinding!!.shortcutIcon.setOnClickListener {
                openImageLauncher?.launch("image/*")
            }

            dialogShortcutBinding!!.imageScaleSwitch.setOnCheckedChangeListener { _, isChecked ->
                preferences.edit {
                    putBoolean(
                        "shouldStretchIcon",
                        isChecked
                    )
                }
                refreshShortcutDialogIcon()
            }

            MaterialAlertDialogBuilder(context)
                .setTitle(R.string.create_shortcut)
                .setView(dialogShortcutBinding!!.root)
                .setPositiveButton(android.R.string.ok) { _, _ ->
                    val shortcutName = dialogShortcutBinding!!.shortcutNameInput.text.toString()
                    if (shortcutName.isEmpty()) {
                        Toast.makeText(
                            context,
                            R.string.shortcut_name_empty,
                            Toast.LENGTH_LONG
                        ).show()
                        return@setPositiveButton
                    }
                    val iconBitmap =
                        (dialogShortcutBinding!!.shortcutIcon.drawable as BitmapDrawable).bitmap
                    val shortcutManager = activity.getSystemService(ShortcutManager::class.java)

                    CoroutineScope(Dispatchers.IO).launch {
                        val icon = Icon.createWithBitmap(iconBitmap)
                        val shortcut = ShortcutInfo.Builder(context, game.shortcutId(shortcutName))
                            .setShortLabel(shortcutName)
                            .setIcon(icon)
                            .setIntent(
                                game.launchIntent.apply {
                                    putExtra("launchedFromShortcut", true)
                                }
                            )
                            .build()

                        shortcutManager?.requestPinShortcut(shortcut, null)
                        imagePath = null
                    }
                }
                .setNegativeButton(android.R.string.cancel) { _, _ ->
                    imagePath = null
                }
                .show()

            bottomSheetDialog.dismiss()
        }

        bottomSheetView.findViewById<MaterialButton>(R.id.mods).setOnClickListener {
            val action = ModsFragmentDirections.actionGlobalModsFragment(
                holder.game.titleId,
                holder.game.title
            )
            view.findNavController().navigate(action)
            bottomSheetDialog.dismiss()
        }

        bottomSheetView.findViewById<MaterialButton>(R.id.cheats).setOnClickListener {
            val action = CheatsFragmentDirections.actionGlobalCheatsFragment(holder.game.titleId)
            view.findNavController().navigate(action)
            bottomSheetDialog.dismiss()
        }

        bottomSheetView.findViewById<MaterialButton>(R.id.gp_game_font).apply {
            isEnabled = game.titleId != 0L
            setOnClickListener {
                org.citra.citra_emu.fragments.GameFontDialog().apply {
                    arguments = android.os.Bundle().apply { putLong("title", game.titleId) }
                }.show(activity.supportFragmentManager, "gp_game_font")
                bottomSheetDialog.dismiss()
            }
        }
        bottomSheetView.findViewById<MaterialButton>(R.id.application_settings).setOnClickListener {
            SettingsActivity.launch(
                context,
                SettingsFile.FILE_NAME_CONFIG,
                String.format("%016X", holder.game.titleId),
                holder.game.title
            )
            bottomSheetDialog.dismiss()
        }

        val compressDecompressButton = bottomSheetView.findViewById<MaterialButton>(
            R.id.compress_decompress
        )
        if (game.isInstalled) {
            compressDecompressButton.setOnClickListener {
                Toast.makeText(
                    context,
                    context.getString(R.string.compress_decompress_installed_app),
                    Toast.LENGTH_LONG
                ).show()
            }
            compressDecompressButton.alpha = 0.38f
        } else {
            compressDecompressButton.setOnClickListener {
                val shouldCompress = !game.isCompressed
                val recommendedExt = NativeLibrary.getRecommendedExtension(
                    holder.game.path,
                    shouldCompress
                )
                val baseName = holder.game.filename.substringBeforeLast('.')
                onRequestCompressOrDecompress?.invoke(
                    holder.game.path,
                    "$baseName.$recommendedExt",
                    shouldCompress
                )
                bottomSheetDialog.dismiss()
            }
        }
        compressDecompressButton.text =
            context.getString(if (!game.isCompressed) R.string.compress else R.string.decompress)

        bottomSheetView.findViewById<MaterialButton>(R.id.menu_button_open).setOnClickListener {
            showOpenContextMenu(it, game)
        }

        bottomSheetView.findViewById<MaterialButton>(
            R.id.menu_button_uninstall
        ).setOnClickListener {
            showUninstallContextMenu(it, game, bottomSheetDialog)
        }

        bottomSheetView.findViewById<MaterialButton>(R.id.delete_cache).setOnClickListener {
            MaterialAlertDialogBuilder(context)
                .setTitle(R.string.delete_shader_cache)
                .setPositiveButton(android.R.string.ok) { _, _ ->
                    val progToast = Toast.makeText(
                        CitraApplication.appContext,
                        R.string.deleting_shader_cache,
                        Toast.LENGTH_LONG
                    )
                    progToast.show()

                    activity.lifecycleScope.launch(Dispatchers.IO) {
                        val cleared = CiaQueue.exclusive {
                            NativeLibrary.deleteVulkanShaderCache(game.titleId)
                        }

                        activity.runOnUiThread {
                            progToast.cancel()
                            Toast.makeText(
                                CitraApplication.appContext,
                                if (cleared) activity.getString(R.string.shader_cache_deleted)
                                else activity.ciaText("缓存未清理完成，请退出游戏并等待安装或迁移结束后重试",
                                    "Cache not fully cleared. Close games and finish installation or migration first."),
                                Toast.LENGTH_SHORT
                            ).show()
                        }
                    }
                }
                .setNegativeButton(android.R.string.cancel) { dialog, _ ->
                    dialog.dismiss()
                }
                .show()
        }

        val bottomSheetBehavior = bottomSheetDialog.getBehavior()
        bottomSheetBehavior.skipCollapsed = true
        bottomSheetBehavior.state = BottomSheetBehavior.STATE_EXPANDED

        bottomSheetDialog.show()
    }

    private fun refreshShortcutDialogIcon() {
        if (imagePath != null) {
            val originalBitmap = BitmapFactory.decodeStream(
                CitraApplication.appContext.contentResolver.openInputStream(
                    imagePath!!.toUri()
                )
            )
            val scaledBitmap = {
                val preferences =
                    PreferenceManager.getDefaultSharedPreferences(CitraApplication.appContext)
                if (preferences.getBoolean("shouldStretchIcon", true)) {
                    // stretch to fit
                    originalBitmap.scale(108, 108)
                } else {
                    // Zoom in to fit the bitmap while keeping the aspect ratio
                    val width = originalBitmap.width
                    val height = originalBitmap.height
                    val targetSize = 108

                    if (width > height) {
                        // Landscape orientation
                        val scaleFactor = targetSize.toFloat() / height
                        val scaledWidth = (width * scaleFactor).toInt()
                        val scaledBmp = originalBitmap.scale(scaledWidth, targetSize)

                        val startX = (scaledWidth - targetSize) / 2
                        Bitmap.createBitmap(scaledBmp, startX, 0, targetSize, targetSize)
                    } else {
                        val scaleFactor = targetSize.toFloat() / width
                        val scaledHeight = (height * scaleFactor).toInt()
                        val scaledBmp = originalBitmap.scale(targetSize, scaledHeight)

                        val startY = (scaledHeight - targetSize) / 2
                        Bitmap.createBitmap(scaledBmp, 0, startY, targetSize, targetSize)
                    }
                }
            }()
            dialogShortcutBinding!!.shortcutIcon.setImageBitmap(scaledBitmap)
        }
    }

    private class DiffCallback : DiffUtil.ItemCallback<Game>() {
        override fun areItemsTheSame(oldItem: Game, newItem: Game): Boolean {
            return oldItem.path == newItem.path && oldItem.isInstalled == newItem.isInstalled &&
                oldItem.mediaType == newItem.mediaType
        }

        override fun areContentsTheSame(oldItem: Game, newItem: Game): Boolean = oldItem == newItem
    }
}
