// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

package org.citra.citra_emu.fragments

import org.citra.citra_emu.contracts.locatedIn
import android.os.Bundle
import android.view.LayoutInflater
import android.view.View
import android.view.ViewGroup
import androidx.activity.result.contract.ActivityResultContracts
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.updatePadding
import androidx.fragment.app.Fragment
import androidx.fragment.app.activityViewModels
import androidx.lifecycle.lifecycleScope
import androidx.navigation.findNavController
import androidx.recyclerview.widget.GridLayoutManager
import com.google.android.material.transition.MaterialSharedAxis
import java.io.IOException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.citra.citra_emu.R
import org.citra.citra_emu.adapters.DriverAdapter
import org.citra.citra_emu.databinding.FragmentDriverManagerBinding
import org.citra.citra_emu.utils.FileUtil.inputStream
import org.citra.citra_emu.utils.GpuDriverHelper
import org.citra.citra_emu.utils.driverDigest
import org.citra.citra_emu.viewmodel.DriverViewModel
import org.citra.citra_emu.viewmodel.HomeViewModel

class DriverManagerFragment : Fragment() {
    private var _binding: FragmentDriverManagerBinding? = null
    private val binding get() = _binding!!

    private val homeViewModel: HomeViewModel by activityViewModels()
    private val driverViewModel: DriverViewModel by activityViewModels()

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enterTransition = MaterialSharedAxis(MaterialSharedAxis.X, true)
        returnTransition = MaterialSharedAxis(MaterialSharedAxis.X, false)
        reenterTransition = MaterialSharedAxis(MaterialSharedAxis.X, false)
    }

    override fun onCreateView(
        inflater: LayoutInflater,
        container: ViewGroup?,
        savedInstanceState: Bundle?
    ): View {
        _binding = FragmentDriverManagerBinding.inflate(inflater)
        return binding.root
    }

    override fun onViewCreated(view: View, savedInstanceState: Bundle?) {
        super.onViewCreated(view, savedInstanceState)
        homeViewModel.setNavigationVisibility(visible = false, animated = true)
        homeViewModel.setStatusBarShadeVisibility(visible = false)

        if (!driverViewModel.isInteractionAllowed) {
            DriversLoadingDialogFragment().show(
                childFragmentManager,
                DriversLoadingDialogFragment.TAG
            )
        }

        binding.toolbarDrivers.setNavigationOnClickListener {
            binding.root.findNavController().popBackStack()
        }

        binding.retryDriver.setOnClickListener { driverViewModel.retryInstalledDriver() }

        binding.buttonInstall.setOnClickListener {
            getDriver.launch(arrayOf("application/zip"))
        }

        if (savedInstanceState == null && !GpuDriverHelper.isAdrenoGpu()) {
            MessageDialogFragment.newInstance(
                R.string.custom_driver_non_adreno_warning,
                R.string.custom_driver_non_adreno_warning_description
            ).show(childFragmentManager, MessageDialogFragment.TAG)
        }

        binding.listDrivers.apply {
            layoutManager = GridLayoutManager(
                requireContext(),
                resources.getInteger(R.integer.game_grid_columns)
            )
            adapter = DriverAdapter(driverViewModel)
        }

        viewLifecycleOwner.lifecycleScope.apply {
            launch {
                driverViewModel.isDriverReady.collect { ready ->
                    binding.retryDriver.visibility =
                        if (ready && GpuDriverHelper.canRetryInstalled) View.VISIBLE else View.GONE
                    if (ready) {
                        binding.driverStatus.text = GpuDriverHelper.statusText()
                        (binding.listDrivers.adapter as DriverAdapter).apply {
                            notifyItemRangeChanged(0, itemCount)
                        }
                    }
                }
            }
            launch {
                driverViewModel.driverList.collectLatest {
                    val adapter = binding.listDrivers.adapter as DriverAdapter
                    adapter.submitList(it) {
                        adapter.notifyItemRangeChanged(0, adapter.itemCount)
                    }
                }
            }
        }

        setInsets()
    }

    override fun onStop() {
        super.onStop()
        // Opening the system file picker, backgrounding and rotation also stop the
        // fragment. Only popping the manager should commit the pending selection.
        if (isRemoving) driverViewModel.onCloseDriverManager()
    }

    private fun setInsets() = ViewCompat.setOnApplyWindowInsetsListener(
        binding.root
    ) { _: View, windowInsets: WindowInsetsCompat ->
        val barInsets = windowInsets.getInsets(WindowInsetsCompat.Type.systemBars())
        val cutoutInsets = windowInsets.getInsets(WindowInsetsCompat.Type.displayCutout())

        val leftInsets = barInsets.left + cutoutInsets.left
        val rightInsets = barInsets.right + cutoutInsets.right

        val mlpAppBar = binding.toolbarDrivers.layoutParams as ViewGroup.MarginLayoutParams
        mlpAppBar.leftMargin = leftInsets
        mlpAppBar.rightMargin = rightInsets
        binding.toolbarDrivers.layoutParams = mlpAppBar

        val mlplistDrivers = binding.listDrivers.layoutParams as ViewGroup.MarginLayoutParams
        mlplistDrivers.leftMargin = leftInsets
        mlplistDrivers.rightMargin = rightInsets
        binding.listDrivers.layoutParams = mlplistDrivers

        val fabSpacing = resources.getDimensionPixelSize(R.dimen.spacing_fab)
        binding.driverStatus.updatePadding(
            left = leftInsets + resources.getDimensionPixelSize(R.dimen.spacing_large),
            right = rightInsets + resources.getDimensionPixelSize(R.dimen.spacing_large)
        )

        val mlpFab =
            binding.buttonInstall.layoutParams as ViewGroup.MarginLayoutParams
        mlpFab.leftMargin = leftInsets + fabSpacing
        mlpFab.rightMargin = rightInsets + fabSpacing
        mlpFab.bottomMargin = barInsets.bottom + fabSpacing
        binding.buttonInstall.layoutParams = mlpFab

        binding.listDrivers.updatePadding(
            bottom = barInsets.bottom +
                resources.getDimensionPixelSize(R.dimen.spacing_bottom_list_fab)
        )

        windowInsets
    }

    private val getDriver =
        registerForActivityResult(ActivityResultContracts.OpenDocument().locatedIn("driver")) { result ->
            if (result == null) {
                return@registerForActivityResult
            }

            val model = driverViewModel
            val invalid = getString(R.string.select_gpu_driver_error)
            val duplicate = getString(R.string.driver_already_installed)
            val conflict = getString(R.string.gp_driver_package_conflict)
            IndeterminateProgressDialogFragment.newInstance(
                R.string.installing_driver,
                false
            ) {
                try {
                    val metadata = GpuDriverHelper.getMetadataFromZip(result.inputStream())
                    if (metadata.name.isNullOrBlank()) return@newInstance invalid
                    // The picker may return to a newly recreated activity with a slow provider.
                    model.areDriversLoading.first { !it }
                    val pending = withContext(Dispatchers.Main.immediate) {
                        model.pendingDriver(metadata)
                    }
                    if (pending != null) {
                        val same = try {
                            driverDigest(pending.first.inputStream()).contentEquals(
                                driverDigest(result.inputStream())
                            )
                        } catch (_: IOException) {
                            false
                        } catch (_: SecurityException) {
                            false
                        }
                        if (!same) return@newInstance conflict
                        return@newInstance withContext(Dispatchers.Main.immediate) {
                            if (model.restorePendingDriver(pending)) Any() else conflict
                        }
                    }
                    if (model.driverList.value.any {
                            it.second == metadata && it.first != GpuDriverHelper.BUILT_IN_DRIVER
                        }
                    ) return@newInstance duplicate
                    val driverFile = GpuDriverHelper.copyDriverToExternalStorage(result, metadata)
                        ?: return@newInstance invalid
                    withContext(Dispatchers.Main.immediate) {
                        model.addDriver(driverFile.uri to metadata)
                    }
                } catch (_: IOException) {
                    invalid
                } catch (_: SecurityException) {
                    invalid
                }
            }.show(childFragmentManager, IndeterminateProgressDialogFragment.TAG)
        }
}
