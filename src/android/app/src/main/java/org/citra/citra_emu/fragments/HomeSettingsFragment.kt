// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

package org.citra.citra_emu.fragments

import android.content.ClipData
import android.content.Intent
import android.os.Bundle
import android.view.LayoutInflater
import android.view.View
import android.view.ViewGroup
import android.view.ViewGroup.MarginLayoutParams
import android.widget.Toast
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.FileProvider
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.updatePadding
import androidx.core.widget.doOnTextChanged
import androidx.documentfile.provider.DocumentFile
import androidx.fragment.app.Fragment
import androidx.fragment.app.activityViewModels
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.lifecycleScope
import androidx.lifecycle.repeatOnLifecycle
import androidx.navigation.findNavController
import androidx.navigation.fragment.findNavController
import androidx.preference.PreferenceManager
import androidx.recyclerview.widget.GridLayoutManager
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import com.google.android.material.transition.MaterialSharedAxis
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.citra.citra_emu.CitraApplication
import org.citra.citra_emu.HomeNavigationDirections
import org.citra.citra_emu.R
import org.citra.citra_emu.utils.CrashFeedback
import org.citra.citra_emu.utils.CrashLogs
import org.citra.citra_emu.adapters.HomeSettingAdapter
import org.citra.citra_emu.databinding.DialogSoftwareKeyboardBinding
import org.citra.citra_emu.databinding.FragmentHomeSettingsBinding
import org.citra.citra_emu.features.settings.SettingKeys
import org.citra.citra_emu.features.settings.model.CitraSettings
import org.citra.citra_emu.features.settings.ui.SettingsActivity
import org.citra.citra_emu.features.settings.utils.SettingsFile
import org.citra.citra_emu.features.updatechecker.UpdateChecker
import org.citra.citra_emu.model.Game
import org.citra.citra_emu.model.HomeHeading
import org.citra.citra_emu.model.HomeRow
import org.citra.citra_emu.model.HomeSetting
import org.citra.citra_emu.ui.main.MainActivity
import org.citra.citra_emu.utils.BuildUtil
import org.citra.citra_emu.utils.GpuDriverHelper
import org.citra.citra_emu.utils.Log
import org.citra.citra_emu.utils.PermissionsHandler
import org.citra.citra_emu.utils.createLogSnapshot
import org.citra.citra_emu.viewmodel.DriverViewModel
import org.citra.citra_emu.viewmodel.HomeViewModel

class HomeSettingsFragment : Fragment() {
    private var _binding: FragmentHomeSettingsBinding? = null
    private val binding get() = _binding!!

    private lateinit var mainActivity: MainActivity

    private val homeViewModel: HomeViewModel by activityViewModels()
    private val driverViewModel: DriverViewModel by activityViewModels()

    private val preferences
        get() =
            PreferenceManager.getDefaultSharedPreferences(CitraApplication.appContext)

    /** What Check For Updates shows under its name: this version, a check, or a release found. */
    private val updateDetails = MutableStateFlow("")

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        reenterTransition = MaterialSharedAxis(MaterialSharedAxis.X, false)
    }

    override fun onCreateView(
        inflater: LayoutInflater,
        container: ViewGroup?,
        savedInstanceState: Bundle?
    ): View {
        _binding = FragmentHomeSettingsBinding.inflate(layoutInflater)
        return binding.root
    }

    override fun onViewCreated(view: View, savedInstanceState: Bundle?) {
        mainActivity = requireActivity() as MainActivity

        val optionsList = listOfNotNull<HomeRow>(
            HomeHeading(R.string.gp_home_emulator),
            HomeSetting(
                R.string.grid_menu_core_settings,
                R.string.settings_description,
                R.drawable.ic_settings,
                { SettingsActivity.launch(requireContext(), SettingsFile.FILE_NAME_CONFIG, "") }
            ),
            HomeSetting(
                R.string.preferences_controls,
                R.string.gp_controls_summary,
                R.drawable.ic_controls_settings,
                { SettingsActivity.launch(requireContext(), CitraSettings.SECTION_CONTROLS, "") }
            ),
            HomeSetting(
                R.string.preferences_layout,
                R.string.gp_layout_summary,
                R.drawable.ic_fit_screen,
                { SettingsActivity.launch(requireContext(), CitraSettings.SECTION_LAYOUT, "") }
            ),
            HomeHeading(R.string.gp_home_manage),
            HomeSetting(
                R.string.install_game_content,
                R.string.install_game_content_description,
                R.drawable.ic_install,
                { mainActivity.showCiaInstaller() }
            ),
            HomeSetting(
                R.string.select_games_folder,
                R.string.select_games_folder_description,
                R.drawable.ic_add,
                {
                    GameFoldersDialogFragment().show(
                        childFragmentManager,
                        GameFoldersDialogFragment.TAG
                    )
                },
                details = homeViewModel.gamesDir
            ),
            HomeSetting(
                R.string.select_citra_user_folder,
                R.string.select_citra_user_folder_home_description,
                R.drawable.ic_home,
                { PermissionsHandler.compatibleSelectDirectory(mainActivity.openCitraDirectory) },
                details = homeViewModel.userDir
            ),
            HomeSetting(
                R.string.setup_system_files,
                R.string.setup_system_files_description,
                R.drawable.ic_system_update,
                {
                    exitTransition = MaterialSharedAxis(MaterialSharedAxis.X, true)
                    parentFragmentManager.primaryNavigationFragment?.findNavController()
                        ?.navigate(R.id.action_homeSettingsFragment_to_systemFilesFragment)
                }
            ),
            HomeHeading(R.string.gp_home_driver),
            HomeSetting(
                R.string.gpu_driver_manager,
                R.string.install_gpu_driver_description,
                R.drawable.ic_install_driver,
                {
                    binding.root.findNavController()
                        .navigate(R.id.action_homeSettingsFragment_to_driverManagerFragment)
                },
                { GpuDriverHelper.supportsCustomDriverLoading() },
                R.string.custom_driver_not_supported,
                R.string.custom_driver_not_supported_description,
                driverViewModel.selectedDriverMetadata
            ),
            HomeHeading(R.string.gp_home_network),
            HomeSetting(
                R.string.multiplayer,
                R.string.multiplayer_description,
                R.drawable.ic_multiplayer,
                { mainActivity.displayMultiplayerDialog() }
            ),
            HomeSetting(
                R.string.artic_base_connect,
                R.string.artic_base_connect_description,
                R.drawable.ic_network,
                {
                    val inflater = LayoutInflater.from(context)
                    val inputBinding = DialogSoftwareKeyboardBinding.inflate(inflater)
                    var textInputValue: String = preferences.getString(
                        SettingKeys.last_artic_base_addr(),
                        ""
                    )!!

                    inputBinding.editTextInput.setText(textInputValue)
                    inputBinding.editTextInput.doOnTextChanged { text, _, _, _ ->
                        textInputValue = text.toString()
                    }

                    val dialog = context?.let {
                        MaterialAlertDialogBuilder(it)
                            .setView(inputBinding.root)
                            .setTitle(getString(R.string.artic_base_enter_address))
                            .setPositiveButton(android.R.string.ok) { _, _ ->
                                if (textInputValue.isNotEmpty()) {
                                    preferences.edit()
                                        .putString(
                                            SettingKeys.last_artic_base_addr(),
                                            textInputValue
                                        )
                                        .apply()
                                    val menu = Game(
                                        title = getString(R.string.artic_base),
                                        path = "articbase://$textInputValue",
                                        filename = ""
                                    )
                                    val action =
                                        HomeNavigationDirections.actionGlobalEmulationActivity(menu)
                                    binding.root.findNavController().navigate(action)
                                }
                            }
                            .setNegativeButton(android.R.string.cancel) { _, _ -> }
                            .show()
                    }
                }
            ),
            HomeHeading(R.string.gp_home_maintenance),
            HomeSetting(
                R.string.gp_feedback,
                R.string.gp_feedback_description,
                R.drawable.ic_info_outline,
                { CrashFeedback.open(requireActivity()) }
            ),
            HomeSetting(
                R.string.share_log,
                R.string.share_log_description,
                R.drawable.ic_share,
                { shareLog() }
            ),
            if (!BuildUtil.supportsGpUpdates) {
                null
            } else {
                HomeSetting(
                    R.string.check_for_updates,
                    R.string.update_home_description,
                    R.drawable.ic_system_update,
                    { checkForUpdates() },
                    details = updateDetails
                )
            },
            HomeSetting(
                R.string.preferences_theme,
                R.string.theme_and_color_description,
                R.drawable.ic_palette,
                { SettingsActivity.launch(requireContext(), CitraSettings.SECTION_THEME, "") }
            ),
            HomeSetting(
                R.string.about,
                R.string.about_description,
                R.drawable.ic_info_outline,
                {
                    exitTransition = MaterialSharedAxis(MaterialSharedAxis.X, true)
                    parentFragmentManager.primaryNavigationFragment?.findNavController()
                        ?.navigate(R.id.action_homeSettingsFragment_to_aboutFragment)
                }
            ),
        )

        binding.homeSettingsList.apply {
            layoutManager = GridLayoutManager(
                requireContext(),
                resources.getInteger(R.integer.game_grid_columns)
            ).apply {
                val columns = spanCount
                spanSizeLookup = object : GridLayoutManager.SpanSizeLookup() {
                    override fun getSpanSize(position: Int) =
                        if (optionsList[position] is HomeHeading) columns else 1
                }
            }
            adapter = HomeSettingAdapter(
                requireActivity() as AppCompatActivity,
                viewLifecycleOwner,
                optionsList
            )
        }

        if (BuildUtil.supportsGpUpdates) {
            viewLifecycleOwner.lifecycleScope.launch {
                viewLifecycleOwner.repeatOnLifecycle(Lifecycle.State.STARTED) {
                    combine(UpdateChecker.available, UpdateChecker.checking) { release, checking ->
                        val appName = getString(R.string.app_name)
                        when {
                            checking -> getString(R.string.update_checking)
                            release == null ->
                                getString(
                                    R.string.update_installed,
                                    appName,
                                    UpdateChecker.installedVersion
                                )
                            release.candidate ->
                                getString(R.string.update_title_candidate, appName, release.name)
                            else -> getString(R.string.update_title, appName, release.name)
                        }
                    }.collect { updateDetails.value = it }
                }
            }
        }

        setInsets()
    }

    /** Looks for a newer release, and shows the one found or says there is none. */
    private fun checkForUpdates() {
        if (UpdateChecker.checking.value) {
            return
        }
        val context = requireContext().applicationContext
        viewLifecycleOwner.lifecycleScope.launch {
            try {
                if (UpdateChecker.check() != null) {
                    UpdateDialogFragment.showIfNotShown(requireActivity().supportFragmentManager)
                } else {
                    Toast.makeText(
                        context,
                        getString(
                            R.string.update_none,
                            getString(R.string.app_name),
                            UpdateChecker.installedVersion
                        ),
                        Toast.LENGTH_SHORT
                    ).show()
                }
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Toast.makeText(
                    context,
                    getString(R.string.update_check_failed, UpdateChecker.errorText(context, e)),
                    Toast.LENGTH_LONG
                ).show()
            }
        }
    }

    override fun onStart() {
        super.onStart()
        exitTransition = null
        homeViewModel.setNavigationVisibility(visible = true, animated = true)
        homeViewModel.setStatusBarShadeVisibility(visible = true)
    }

    override fun onDestroyView() {
        super.onDestroyView()
        _binding = null
    }

    private var shareJob: Job? = null

    private fun shareLog() {
        if (shareJob?.isActive == true) return
        shareJob = viewLifecycleOwner.lifecycleScope.launch {
            val saved = withContext(Dispatchers.IO) { CrashLogs.reports() }
            if (saved.isEmpty()) {
                sendLog(null)
                return@launch
            }
            val labels = listOf(getString(R.string.compat_normal_log)) + saved.map {
                getString(R.string.compat_saved_log, java.util.Date(it.lastModified()))
            }
            MaterialAlertDialogBuilder(requireContext())
                .setTitle(R.string.share_log)
                .setItems(labels.toTypedArray()) { _, index -> sendLog(saved.getOrNull(index - 1)) }
                .setNegativeButton(android.R.string.cancel, null)
                .show()
        }
    }

    private fun sendLog(saved: java.io.File?) {
        val app = requireContext().applicationContext
        val launched = Log.gameLaunched
        shareJob = viewLifecycleOwner.lifecycleScope.launch {
            try {
                val uri = withContext(Dispatchers.IO) {
                    if (saved != null) {
                        val snapshot = createLogSnapshot(app.cacheDir, true) { saved.inputStream() }
                            ?: return@withContext null
                        return@withContext FileProvider.getUriForFile(
                            app, "${app.packageName}.sharedlogs", snapshot
                        )
                    }
                    Log.flush()
                    val logs = DocumentFile.fromTreeUri(app, PermissionsHandler.citraDirectory)
                        ?.findFile("log") ?: return@withContext null
                    val file = createLogSnapshot(app.cacheDir, launched) { name ->
                        logs.findFile(name)?.let { app.contentResolver.openInputStream(it.uri) }
                    } ?: return@withContext null
                    FileProvider.getUriForFile(app, "${app.packageName}.sharedlogs", file)
                }
                if (uri != null) {
                    val send = Intent(Intent.ACTION_SEND).apply {
                        type = "text/plain"
                        putExtra(Intent.EXTRA_STREAM, uri)
                        clipData = ClipData.newRawUri("Azahar log", uri)
                        addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
                    }
                    startActivity(Intent.createChooser(send, getText(R.string.share_log)))
                    return@launch
                }
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                android.util.Log.w("Azahar", "Could not share log", e)
            }
            Toast.makeText(app, R.string.share_log_not_found, Toast.LENGTH_LONG).show()
        }
    }

    private fun setInsets() = ViewCompat.setOnApplyWindowInsetsListener(
        binding.root
    ) { view: View, windowInsets: WindowInsetsCompat ->
        val barInsets = windowInsets.getInsets(WindowInsetsCompat.Type.systemBars())
        val cutoutInsets = windowInsets.getInsets(WindowInsetsCompat.Type.displayCutout())
        val spacingNavigation = resources.getDimensionPixelSize(R.dimen.spacing_navigation)
        val spacingNavigationRail =
            resources.getDimensionPixelSize(R.dimen.spacing_navigation_rail)

        val leftInsets = barInsets.left + cutoutInsets.left
        val rightInsets = barInsets.right + cutoutInsets.right

        binding.scrollViewSettings.updatePadding(
            top = barInsets.top,
            bottom = barInsets.bottom
        )

        val mlpScrollSettings = binding.scrollViewSettings.layoutParams as MarginLayoutParams
        mlpScrollSettings.leftMargin = leftInsets
        mlpScrollSettings.rightMargin = rightInsets
        binding.scrollViewSettings.layoutParams = mlpScrollSettings

        binding.linearLayoutSettings.updatePadding(bottom = spacingNavigation)

        if (view.layoutDirection == View.LAYOUT_DIRECTION_LTR) {
            binding.linearLayoutSettings.updatePadding(left = spacingNavigationRail)
        } else {
            binding.linearLayoutSettings.updatePadding(right = spacingNavigationRail)
        }

        windowInsets
    }
}
