// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include "common/gpu_fault.h"
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <new>
#include <span>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#include <boost/container/static_vector.hpp>

#ifdef __ANDROID__
#include <sys/resource.h>
#include <unistd.h>
#endif
#if defined(__unix__) || defined(__APPLE__)
#include <dlfcn.h>
#endif

#include "common/app_storage.h"
#include "common/common_paths.h"
#include "common/file_util.h"
#include "common/hash.h"
#include "common/hitch_tracker.h"
#include "common/logging/log.h"
#include "common/microprofile.h"
#include "common/scope_exit.h"
#include "common/rf_render_compat.h"
#include "common/settings.h"
#include "common/trace_markers.h"
#include "core/core.h"
#include "core/loader/loader.h"
#include "video_core/pica/shader_setup.h"
#include "video_core/renderer_vulkan/vk_cache_load_policy.h"
#include "video_core/renderer_vulkan/pica_to_vk.h"
#include "video_core/renderer_vulkan/vk_compiler_worker_policy.h"
#include "video_core/renderer_vulkan/vk_descriptor_update_queue.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_render_manager.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/perf_lab.h"
#include "video_core/shader/generator/glsl_fs_shader_gen.h"
#include "video_core/shader/generator/glsl_shader_gen.h"
#include "video_core/shader/generator/spv_fs_shader_gen.h"
#include "video_core/shader/generator/spv_vs_shader_gen.h"

using namespace Pica::Shader::Generator;
using Pica::Shader::FSConfig;

MICROPROFILE_DEFINE(Vulkan_Bind, "Vulkan", "Pipeline Bind", MP_RGB(192, 32, 32));

namespace Vulkan {

namespace {

unsigned CompilerWorkersPerPool() {
    const auto concurrency = std::thread::hardware_concurrency();
#ifdef __ANDROID__
    const auto decision = CompilerWorkerPolicy::Resolve(concurrency, sysconf(_SC_PHYS_PAGES),
                                                        sysconf(_SC_PAGESIZE));
    if (decision.limited) {
        LOG_INFO(Render_Vulkan, "Low RAM: {} workers per background pipeline and shader pool",
                 decision.workers_per_pool);
    }
    return decision.workers_per_pool;
#else
    return CompilerWorkerPolicy::Resolve(concurrency, 0, 0).workers_per_pool;
#endif
}

/// What heads a file of the driver's pipeline cache: the driver it is for, in full (identity_size
/// bytes follow), then the driver's own data
struct DriverCacheFileHeader {
    std::array<char, 8> magic;
    /// Seconds since the epoch: when the file was last written or loaded, which tells the
    /// drivers in use from those that are not. Loaded counts: a driver whose pipelines are all
    /// stored does not write its file again, and by the time of writing alone the driver used
    /// every day had the oldest file (the app's own driver lost its cache to five others tried
    /// after it).
    u64 used_at;
    u32 identity_size;
    u32 reserved;
};
static_assert(sizeof(DriverCacheFileHeader) == 24);

constexpr std::array<char, 8> DRIVER_CACHE_MAGIC{'A', 'Z', 'D', 'R', 'V', 'P', 'C', '1'};

/// Files of the driver's pipeline cache a title keeps, one per driver, those used last:
/// switching between several drivers keeps each one's pipelines, and a driver tried once, or
/// the version of a driver before its update, does not stay on the disk for good
constexpr std::size_t MAX_DRIVER_CACHES = 6;
// Driver data is optional. Bound the temporary host allocation without
// deleting a large cache which another build may be able to use.
constexpr u64 MAX_DRIVER_FILE = 256ull << 20;

constexpr std::size_t DriverPayloadLimit(std::size_t identity_size) {
    constexpr std::size_t budget = MAX_DRIVER_FILE - sizeof(DriverCacheFileHeader);
    return identity_size < budget ? budget - identity_size : 0;
}
static_assert(DriverPayloadLimit(MAX_DRIVER_FILE) == 0);
static_assert(DriverPayloadLimit(1) + 1 + sizeof(DriverCacheFileHeader) == MAX_DRIVER_FILE);

bool RecoverDriverFile(const std::string& path) {
    if (FileUtil::Exists(path)) {
        return true;
    }
    const auto backup = path + ".bak";
    return !FileUtil::Exists(backup) || FileUtil::Rename(backup, path);
}

bool PublishDriverFile(const std::string& path, const std::string& temp) {
    if (FileUtil::CanAtomicRename()) {
        return FileUtil::Rename(temp, path);
    }
    // SAF providers may reject replacement. Save the original under a
    // sibling name until the new file has been published.
    if (!RecoverDriverFile(path)) {
        return false;
    }
    if (!FileUtil::Exists(path)) {
        return FileUtil::Rename(temp, path);
    }
    const auto backup = path + ".bak";
    if ((FileUtil::Exists(backup) && !FileUtil::Delete(backup)) ||
        !FileUtil::Rename(path, backup)) {
        return false;
    }
    if (!FileUtil::Rename(temp, path)) {
        RecoverDriverFile(path);
        return false;
    }
    FileUtil::Delete(backup);
    return true;
}
/// A file not used for this long goes whatever the count
constexpr u64 DRIVER_CACHE_KEPT_SECONDS = 30 * 24 * 60 * 60;
/// The time of use is renewed in a file loaded when it is older than this
constexpr u64 DRIVER_CACHE_USE_STEP_SECONDS = 60 * 60;

u64 SecondsNow() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count());
}

/// When a title's cache file was last used, 0 for a file not of the per-driver form
u64 DriverCacheUsedAt(const std::string& path) {
    FileUtil::IOFile file{path, "rb"};
    DriverCacheFileHeader header;
    if (!file.IsOpen() || file.ReadBytes(&header, sizeof(header)) != sizeof(header) ||
        header.magic != DRIVER_CACHE_MAGIC) {
        return 0;
    }
    return header.used_at;
}

/// Renews the time of use in a cache file that was loaded, in place, if it is an hour old
void NoteDriverCacheUsed(const std::string& path, u64 used_at) {
    const u64 now = SecondsNow();
    if (now >= used_at && now - used_at < DRIVER_CACHE_USE_STEP_SECONDS) {
        return;
    }
    FileUtil::IOFile file{path, "r+b"};
    if (!file.IsOpen() || !file.Seek(offsetof(DriverCacheFileHeader, used_at), SEEK_SET) ||
        file.WriteBytes(&now, sizeof(now)) != sizeof(now)) {
        LOG_WARNING(Render_Vulkan, "The time of use of a pipeline cache file was not renewed");
    }
}

/// Size and content hash of the library the function is in, "" where it cannot be read. Two
/// builds of a driver that say the same of themselves still differ here. Over the first and the
/// last 8 MiB of a larger library, which the code and its build note are in. Computed once per
/// library and process.
std::string DriverLibraryFingerprint(const void* function, std::string& library_path) {
#if defined(__unix__) || defined(__APPLE__)
    Dl_info info{};
    if (function == nullptr || dladdr(function, &info) == 0 || info.dli_fname == nullptr) {
        return {};
    }
    library_path = info.dli_fname;

    static std::mutex mutex;
    static std::unordered_map<std::string, std::string> known;
    std::scoped_lock lock{mutex};
    if (const auto it = known.find(library_path); it != known.end()) {
        return it->second;
    }
    // A system path, not one of the user's folders: read directly, not through FileUtil
    std::FILE* file = std::fopen(library_path.c_str(), "rb");
    if (file == nullptr) {
        return {};
    }
    constexpr long PART = 8 << 20;
    std::vector<u8> content;
    std::fseek(file, 0, SEEK_END);
    const long size = std::ftell(file);
    bool read_ok = size > 0;
    const auto read_at = [&](long offset, long length) {
        const std::size_t at = content.size();
        content.resize(at + static_cast<std::size_t>(length));
        read_ok = read_ok && std::fseek(file, offset, SEEK_SET) == 0 &&
                  std::fread(content.data() + at, 1, static_cast<std::size_t>(length), file) ==
                      static_cast<std::size_t>(length);
    };
    if (read_ok && size <= 2 * PART) {
        read_at(0, size);
    } else if (read_ok) {
        read_at(0, PART);
        read_at(size - PART, PART);
    }
    std::fclose(file);
    if (!read_ok) {
        return {};
    }
    std::string fingerprint = fmt::format("library {} bytes, content {:016X}", size,
                                          Common::ComputeHash64(content.data(), content.size()));
    known.emplace(library_path, fingerprint);
    return fingerprint;
#else
    return {};
#endif
}

} // Anonymous namespace

u32 AttribBytes(Pica::PipelineRegs::VertexAttributeFormat format, u32 size) {
    switch (format) {
    case Pica::PipelineRegs::VertexAttributeFormat::FLOAT:
        return sizeof(float) * size;
    case Pica::PipelineRegs::VertexAttributeFormat::SHORT:
        return sizeof(u16) * size;
    case Pica::PipelineRegs::VertexAttributeFormat::BYTE:
    case Pica::PipelineRegs::VertexAttributeFormat::UBYTE:
        return sizeof(u8) * size;
    }
    return 0;
}

AttribLoadFlags MakeAttribLoadFlag(Pica::PipelineRegs::VertexAttributeFormat format) {
    switch (format) {
    case Pica::PipelineRegs::VertexAttributeFormat::BYTE:
    case Pica::PipelineRegs::VertexAttributeFormat::SHORT:
        return AttribLoadFlags::Sint;
    case Pica::PipelineRegs::VertexAttributeFormat::UBYTE:
        return AttribLoadFlags::Uint;
    default:
        return AttribLoadFlags::Float;
    }
}

constexpr std::array<vk::DescriptorSetLayoutBinding, 6> BUFFER_BINDINGS = {{
    {0, vk::DescriptorType::eUniformBufferDynamic, 1, vk::ShaderStageFlagBits::eVertex},
    {1, vk::DescriptorType::eUniformBufferDynamic, 1,
     vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eGeometry},
    {2, vk::DescriptorType::eUniformBufferDynamic, 1, vk::ShaderStageFlagBits::eFragment},
    {3, vk::DescriptorType::eUniformTexelBuffer, 1, vk::ShaderStageFlagBits::eFragment},
    {4, vk::DescriptorType::eUniformTexelBuffer, 1, vk::ShaderStageFlagBits::eFragment},
    {5, vk::DescriptorType::eUniformTexelBuffer, 1, vk::ShaderStageFlagBits::eFragment},
}};

template <u32 NumTex0>
constexpr std::array<vk::DescriptorSetLayoutBinding, 4> TEXTURE_BINDINGS = {{
    {0, vk::DescriptorType::eCombinedImageSampler, NumTex0,
     vk::ShaderStageFlagBits::eFragment},                                                  // tex0
    {1, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment}, // tex1
    {2, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment}, // tex2
    {3, vk::DescriptorType::eCombinedImageSampler, 1,
     vk::ShaderStageFlagBits::eFragment}, // tex_color
}};

constexpr std::array<vk::DescriptorSetLayoutBinding, 3> UTILITY_BINDINGS = {{
    {0, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eFragment}, // shadow_buffer
    {1, vk::DescriptorType::eCombinedImageSampler, 1,
     vk::ShaderStageFlagBits::eFragment}, // tex_normal
    // own_color: the colour attachment of the pass, for a shader that reads the pixel it writes
    {2, vk::DescriptorType::eInputAttachment, 1, vk::ShaderStageFlagBits::eFragment},
}};

PipelineCache::PipelineCache(const Instance& instance_, Scheduler& scheduler_,
                             RenderManager& renderpass_cache_, DescriptorUpdateQueue& update_queue_)
    : instance{instance_}, scheduler{scheduler_}, renderpass_cache{renderpass_cache_},
      update_queue{update_queue_},
      num_worker_threads{CompilerWorkersPerPool()},
      pipeline_workers{num_worker_threads, "Pipeline workers"},
      urgent_pipeline_workers{2, "Pipeline urgent"},
      shader_workers{num_worker_threads, "Shader workers"},
      pipeline_optimizer{1, "Pipeline optimizer"},
      descriptor_heaps{
          DescriptorHeap{instance, scheduler.GetMasterSemaphore(), BUFFER_BINDINGS, 32},
          DescriptorHeap{instance, scheduler.GetMasterSemaphore(), TEXTURE_BINDINGS<1>},
          DescriptorHeap{instance, scheduler.GetMasterSemaphore(), UTILITY_BINDINGS, 32}},
      trivial_vertex_shader{
          instance, SPIRV::GenerateTrivialVertexShader(
                        instance.IsShaderClipDistanceSupported(), false,
                        !instance.UseGeometryShaders() &&
                            !instance.IsFragmentShaderBarycentricSupported())},
      wide_trivial_vertex_shader{
          instance, SPIRV::GenerateTrivialVertexShader(
                        instance.IsShaderClipDistanceSupported(), true,
                        !instance.UseGeometryShaders() &&
                            !instance.IsFragmentShaderBarycentricSupported())} {
    scheduler.RegisterOnDispatch([this] { update_queue.Flush(); });
    // Nothing waits for what the optimizer builds, so it gives way to everything else. It is
    // one thread, which this therefore runs on.
    pipeline_optimizer.QueueWork([] {
#ifdef __ANDROID__
        setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 10);
#endif
    });
    // (Done before anything is taken off its list again: EndOptimizerWork)
    pipeline_optimizer.WaitForRequests();
    profile = Pica::Shader::Profile{
        .enable_accurate_mul = false,
        .has_separable_shaders = true,
        .has_clip_planes = instance.IsShaderClipDistanceSupported(),
        .has_geometry_shader = instance.UseGeometryShaders(),
        .has_custom_border_color = instance.IsCustomBorderColorSupported(),
        .has_fragment_shader_interlock = instance.IsFragmentShaderInterlockSupported(),
        .has_fragment_shader_barycentric = instance.IsFragmentShaderBarycentricSupported(),
        .has_blend_minmax_factor = false,
        .has_minus_one_to_one_range = false,
        .has_logic_op = !instance.NeedsLogicOpEmulation(),
        .vk_disable_spirv_optimizer = Settings::values.disable_spirv_optimizer.GetValue(),
        .vk_use_spirv_generator = Settings::values.spirv_shader_gen.GetValue(),
        .vk_precise_math = RFCompat::precise_shader_math && Settings::values.spirv_shader_gen.GetValue(),
        .is_vulkan = true,
    };

    LOG_INFO(Render_Vulkan, "[GP-Config] SPIR-V precise math requested={} active={}",
             RFCompat::precise_shader_math, profile.vk_precise_math != 0);

    const auto& traits = instance.GetAllTraits();
    size_t i = 0;
    for (const auto& it : traits) {
        profile.vk_format_traits[i].transfer_support = it.transfer_support;
        profile.vk_format_traits[i].blit_support = it.blit_support;
        profile.vk_format_traits[i].attachment_support = it.attachment_support;
        profile.vk_format_traits[i].storage_support = it.storage_support;
        profile.vk_format_traits[i].needs_conversion = it.needs_conversion;
        profile.vk_format_traits[i].needs_emulation = it.needs_emulation;
        profile.vk_format_traits[i].usage_flags = static_cast<u32>(it.usage);
        profile.vk_format_traits[i].aspect_flags = static_cast<u32>(it.aspect);
        profile.vk_format_traits[i].native_format = static_cast<u32>(it.native);
        ++i;
    }

    BuildLayout();
    IdentifyDriver();
}

void PipelineCache::IdentifyDriver() {
    const auto& uuid = instance.GetPipelineCacheUUID();
    std::string uuid_text;
    for (const u8 byte : uuid) {
        uuid_text += fmt::format("{:02x}", byte);
    }
    // The library the device's pipelines are built in: for a driver loaded in place of the
    // system's that is the driver's own file, otherwise the vendor's driver or the loader
    const auto build_function =
        reinterpret_cast<const void*>(VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateGraphicsPipelines);
    std::string library_path;
    const auto fingerprint_start = std::chrono::steady_clock::now();
    const std::string library = DriverLibraryFingerprint(build_function, library_path);
    const double fingerprint_ms = std::chrono::duration<double, std::milli>(
                                      std::chrono::steady_clock::now() - fingerprint_start)
                                      .count();
    driver_identity = fmt::format(
        "vendor {:08X}, device {:08X}, driver id {}, version {:08X}, pipeline cache UUID {}, "
        "name \"{}\", info \"{}\"{}{}",
        instance.GetVendorID(), instance.GetDeviceID(),
        static_cast<u32>(instance.GetDriverID()), instance.GetDriverVersion(), uuid_text,
        instance.GetVendorName(), instance.GetDriverInfo(), library.empty() ? "" : ", ", library);
    driver_key = Common::ComputeHash64(driver_identity.data(), driver_identity.size());
    LOG_INFO(Render_Vulkan, "The driver's pipeline caches are kept as {:016X}: {} ({}, {:.1f} ms)",
             driver_key, driver_identity,
             library_path.empty() ? "the driver's library not found" : library_path,
             fingerprint_ms);
}

std::string PipelineCache::GetDriverCachePath(u64 program_id) const {
    return fmt::format("{}{:016X}-{:X}{:X}-{:016X}.bin", GetPipelineCacheDir(), program_id,
                       instance.GetVendorID(), instance.GetDeviceID(), driver_key);
}

std::string PipelineCache::GetLegacyDriverCachePath(u64 program_id) const {
    return fmt::format("{}{:016X}-{:X}{:X}.bin", GetPipelineCacheDir(), program_id,
                       instance.GetVendorID(), instance.GetDeviceID());
}

bool PipelineCache::WriteDriverCacheFile(const std::string& path,
                                         std::span<const u8> driver_data) const {
    if (driver_data.empty() || driver_data.size() > DriverPayloadLimit(driver_identity.size())) {
        return false;
    }
    DriverCacheFileHeader header{};
    header.magic = DRIVER_CACHE_MAGIC;
    header.used_at = SecondsNow();
    header.identity_size = static_cast<u32>(driver_identity.size());

    // Written next to the file and moved into place, so that being killed while writing does
    // not leave half a cache behind
    const std::string temp_path = path + ".tmp";
    {
        FileUtil::IOFile file{temp_path, "wb"};
        if (!file.IsOpen()) {
            LOG_ERROR(Render_Vulkan, "Unable to open pipeline cache for writing");
            return false;
        }
        if (file.WriteBytes(&header, sizeof(header)) != sizeof(header) ||
            file.WriteBytes(driver_identity.data(), driver_identity.size()) !=
                driver_identity.size() ||
            file.WriteBytes(driver_data.data(), driver_data.size()) != driver_data.size() ||
            !file.Sync() || !file.Close()) {
            LOG_ERROR(Render_Vulkan, "Error during pipeline cache write");
            return false;
        }
    }
    if (!PublishDriverFile(path, temp_path)) {
        LOG_ERROR(Render_Vulkan, "Unable to move the pipeline cache into place");
        return false;
    }
    return true;
}

void PipelineCache::PruneDriverCaches(u64 program_id) const {
    const std::string own_name{FileUtil::GetFilename(GetDriverCachePath(program_id))};
    const std::string prefix = fmt::format("{:016X}-", program_id);
    std::vector<std::pair<u64, std::string>> others;
    const std::string cache_dir = GetPipelineCacheDir();
    FileUtil::ForeachDirectoryEntry(
        nullptr, cache_dir.substr(0, cache_dir.size() - 1),
        [&]([[maybe_unused]] u64* num_entries_out, [[maybe_unused]] const std::string& directory,
            const std::string& virtual_name) {
            if (virtual_name.starts_with(prefix) && virtual_name.ends_with(".bin") &&
                virtual_name != own_name) {
                const std::string path = cache_dir + virtual_name;
                others.emplace_back(DriverCacheUsedAt(path), path);
            }
            return true;
        });
    // Those used last stay next to this driver's file, unless they were not used for a long
    // time (a file of the old naming has no time of use, and goes by the count alone)
    std::sort(others.begin(), others.end(), std::greater<>{});
    const u64 now = SecondsNow();
    for (std::size_t i = 0; i < others.size(); ++i) {
        const u64 used_at = others[i].first;
        const bool too_many = i + 1 >= MAX_DRIVER_CACHES;
        const bool too_old = used_at != 0 && now > used_at &&
                             now - used_at > DRIVER_CACHE_KEPT_SECONDS;
        if (too_many || too_old) {
            LOG_INFO(Render_Vulkan, "Removing the pipeline cache of a driver not used lately: {}",
                     others[i].second);
            FileUtil::Delete(others[i].second);
        }
    }
}

void PipelineCache::BuildLayout() {
    std::array<vk::DescriptorSetLayout, NumRasterizerSets> descriptor_set_layouts;
    descriptor_set_layouts[0] = descriptor_heaps[0].Layout();
    descriptor_set_layouts[1] = descriptor_heaps[1].Layout();
    descriptor_set_layouts[2] = descriptor_heaps[2].Layout();

    const vk::PipelineLayoutCreateInfo layout_info = {
        .setLayoutCount = NumRasterizerSets,
        .pSetLayouts = descriptor_set_layouts.data(),
        .pushConstantRangeCount = 0,
        .pPushConstantRanges = nullptr,
    };
    pipeline_layout = instance.GetDevice().createPipelineLayoutUnique(layout_info);
}

PipelineCache::~PipelineCache() {
    driver_writer.WaitForRequests();
    pipeline_workers.WaitForRequests();
    urgent_pipeline_workers.WaitForRequests();
    EndOptimizerWork();
    shader_workers.WaitForRequests();
    SaveDriverPipelineDiskCache();
}

void PipelineCache::EndOptimizerWork() {
    // The optimizer is one thread that takes a tenth of a second and more over a pipeline, and
    // nothing depends on what it builds: a pipeline it does not come to stays as it was put
    // together from its parts, and is built in one piece in the session that has it next (what
    // was built is in the driver's cache, which is stored after this). Waited for to the end of
    // its list, the load of a save state and the end of a game stood still for as long as the
    // list was, and it is long whenever the driver's cache has few of a title's pipelines in one
    // piece: a first session, a new driver, lists made anew (Luigi's Mansion 2 on an Adreno 650
    // with 780 stored pipelines: 25 and 42 seconds before a save state loaded).
    if (const std::size_t dropped = pipeline_optimizer.DropQueued()) {
        LOG_INFO(Render_Vulkan,
                 "{} pipelines put together from parts were still to be built in one piece: left "
                 "as they are",
                 dropped);
    }
    pipeline_optimizer.WaitForRequests();
}

void PipelineCache::DrainBeforeCacheChange() {
    // End held passes and retire GPU commands before releasing their pipelines.
    if (curr_disk_cache) {
        scheduler.Finish();
        GpuFault::Check();
    }
    // A recorded draw can still build a pipeline on the scheduler worker.
    scheduler.WaitWorker();
    // Pipelines of the caches that go may still be on the workers' lists, and shaders of
    // theirs on the shader workers' (which write into the caches as well)
    shader_workers.WaitForRequests();
    driver_writer.WaitForRequests();
    pipeline_workers.WaitForRequests();
    urgent_pipeline_workers.WaitForRequests();
    EndOptimizerWork();
    current_pipeline = nullptr;
    current_pipeline_cache = nullptr;
}

void PipelineCache::LoadCache(const std::atomic_bool& stop_loading,
                              const VideoCore::DiskResourceLoadCallback& callback) {
    // Loading has all cores; what is still being built when the game starts is held back
    SetBackgroundBuildsThrottled(false);
    DrainBeforeCacheChange();
    disk_enabled = SetCacheLoadFlag(GetProgramID());
    LoadDriverPipelineDiskCache(stop_loading, callback);
    LoadDiskCache(stop_loading, callback);
    if (disk_enabled) {
        QueueClearCacheLoadFlag(GetProgramID());
    }
    SetBackgroundBuildsThrottled(true);
}

void PipelineCache::SwitchCache(u64 title_id, const std::atomic_bool& stop_loading,
                                const VideoCore::DiskResourceLoadCallback& callback) {
    if (curr_disk_cache && GetProgramID() == title_id) {
        LOG_DEBUG(Render_Vulkan,
                  "Skipping pipeline cache switch - already using cache for title_id={:016X}",
                  title_id);
        return;
    }

    // Make sure we have a valid pipeline cache before switching
    if (!driver_pipeline_cache) {
        vk::PipelineCacheCreateInfo cache_info{};
        try {
            driver_pipeline_cache = instance.GetDevice().createPipelineCacheUnique(cache_info);
        } catch (const vk::SystemError& err) {
            LOG_ERROR(Render_Vulkan, "Failed to create pipeline cache: {}", err.what());
            return;
        }
    }

    LOG_INFO(Render_Vulkan, "Switching pipeline cache to title_id={:016X}", title_id);

    SetBackgroundBuildsThrottled(false);
    SCOPE_EXIT({ SetBackgroundBuildsThrottled(true); });
    DrainBeforeCacheChange();
    // Save current driver cache, if one was loaded, update program ID and load the new driver cache
    if (curr_disk_cache) {
        SaveDriverPipelineDiskCache();
    }
    SetProgramID(title_id);
    disk_enabled = SetCacheLoadFlag(title_id);
    LoadDriverPipelineDiskCache(stop_loading, nullptr);

    // Switch the disk shader cache after driver cache is switched
    SwitchDiskCache(title_id, stop_loading, callback);
    if (disk_enabled) {
        QueueClearCacheLoadFlag(title_id);
    }
}

bool PipelineCache::LoadCacheCrashed(u64 title_id) const {
#ifdef ANDROID
    // Android can recover inside SetCacheLoadFlag. Skipping SwitchCache here
    // would leave the previous title's pipelines bound.
    return false;
#else
    return Settings::values.use_disk_shader_cache && !load_flag_titles.contains(title_id) &&
           FileUtil::Exists(GetLoadFlagPath(title_id));
#endif
}

bool PipelineCache::SetCacheLoadFlag(u64 title_id) {
    rebuilding_pipelines = false;
    if (!Settings::values.use_disk_shader_cache || !EnsureDirectories()) {
        return false;
    }
    const auto flag = GetLoadFlagPath(title_id);
#ifdef ANDROID
    struct {
        bool Exists(const std::string& path) const { return FileUtil::Exists(path); }
        bool Create(const std::string& path) const { return FileUtil::CreateEmptyFile(path); }
        bool Remove(const std::string& path) const { return FileUtil::Delete(path); }
        bool Rename(const std::string& from, const std::string& to) const {
            return FileUtil::Rename(from, to);
        }
    } storage;
    const auto mode = CacheLoadPolicy::Begin(storage, flag, [&] {
        const auto driver = GetDriverCachePath(title_id);
        const auto pl = fmt::format("{}/{:016X}_pl", GetTransferableDir(), title_id);
        return std::array{driver, driver + ".bak", GetLegacyDriverCachePath(title_id),
                          pl + ".vkch", pl + ".vkch.bak", pl + "_temp.vkch"};
    });
    if (mode == CacheLoadPolicy::Mode::MemoryOnly) {
        LOG_WARNING(Render_Vulkan, "[GP-Cache] {:016X} recovery unavailable, RAM only", title_id);
        return false;
    }
    rebuilding_pipelines = mode == CacheLoadPolicy::Mode::Rebuild;
    if (rebuilding_pipelines) {
        LOG_WARNING(Render_Vulkan, "[GP-Cache] {:016X} interrupted warmup, rebuilding pipelines",
                    title_id);
    }
#else
    if (!FileUtil::CreateEmptyFile(flag)) {
        LOG_ERROR(Render_Vulkan, "Failed to create the load flag of title_id={:016X}", title_id);
        return false;
    }
    load_flag_titles.insert(title_id);
#endif
    return true;
}

void PipelineCache::QueueClearCacheLoadFlag(u64 title_id) {
    auto path = GetLoadFlagPath(title_id);
    if (rebuilding_pipelines) {
        path += ".retry";
    }
    GpuFault::QueueWork(pipeline_workers, "pipeline cache worker", [path, disk_cache = curr_disk_cache] {
        disk_cache->WaitLoadCachedPipelines();
        if (!GpuFault::Failed() && !FileUtil::Delete(path)) {
            LOG_WARNING(Render_Vulkan, "[GP-Cache] could not clear warmup marker");
        }
    });
}

std::string PipelineCache::GetLoadFlagPath(u64 title_id) const {
    return fmt::format("{}{:016X}-loading.flag", GetPipelineCacheDir(), title_id);
}

void PipelineCache::LoadDriverPipelineDiskCache(
    const std::atomic_bool& stop_loading, const VideoCore::DiskResourceLoadCallback& callback) {
    if (callback) {
        callback(VideoCore::LoadCallbackStage::Build, 0, 1, "Driver Pipeline Cache");
    }
    {
        // Nothing of this title is stored yet, whatever the title before had
        std::scoped_lock lock{driver_cache_mutex};
        driver_cache_stored_size = 0;
        driver_cache_stored_hash = 0;
        driver_cache_writable = disk_enabled;
    }

    const auto load_cache = [this, &callback](std::span<const u8> data = {}) {
        vk::PipelineCacheCreateInfo cache_info{};
        cache_info.initialDataSize = data.size();
        cache_info.pInitialData = data.data();
        const vk::Device device = instance.GetDevice();
        std::scoped_lock lock{driver_cache_mutex};
        try {
            driver_pipeline_cache = device.createPipelineCacheUnique(cache_info);
        } catch (const vk::SystemError& err) {
            LOG_ERROR(Render_Vulkan, "Failed to create pipeline cache: {}", err.what());
            if (data.empty() || err.code().value() == VK_ERROR_DEVICE_LOST) {
                throw;
            }
            // A rejected disk cache gets one retry without initial data.
            data = {};
            try {
                driver_pipeline_cache = device.createPipelineCacheUnique(vk::PipelineCacheCreateInfo{});
            } catch (const vk::SystemError& fallback_error) {
                LOG_ERROR(Render_Vulkan, "Failed to create fallback pipeline cache: {}",
                          fallback_error.what());
                throw;
            }
        }
        if (callback) {
            callback(VideoCore::LoadCallbackStage::Build, 1, 1, "Driver Pipeline Cache");
        }
        if (!data.empty()) {
            driver_cache_stored_size = data.size();
            driver_cache_stored_hash = Common::ComputeHash64(data.data(), data.size());
        }
    };

    // Try to load existing pipeline cache if disk cache is enabled and directories exist
    if (!disk_enabled) {
        load_cache();
        return;
    }

    // The title's cache for this driver: each driver has its own file, named by the hash of the
    // driver's identity and headed by that identity in full
    const u64 program_id = GetProgramID();
    const std::string cache_file_path = GetDriverCachePath(program_id);
    if (!RecoverDriverFile(cache_file_path)) {
        {
            std::scoped_lock lock{driver_cache_mutex};
            driver_cache_writable = false;
        }
        load_cache();
        return;
    }
    const bool legacy = !FileUtil::Exists(cache_file_path);
    const auto path = legacy ? GetLegacyDriverCachePath(program_id) : cache_file_path;
    if (legacy && !FileUtil::Exists(path)) {
        LOG_INFO(Render_Vulkan, "No pipeline cache found for title_id={:016X} and this driver",
                 program_id);
        load_cache();
        return;
    }

    DriverCacheFileHeader header{};
    std::vector<u8> file_data;
    const std::size_t prefix = legacy ? 0 : sizeof(header) + driver_identity.size();
    const auto read_file = [&] {
        FileUtil::IOFile file{path, "rb"};
        if (!file.IsOpen()) {
            return false;
        }
        const auto size = file.GetSize();
        const auto initial = prefix + sizeof(vk::PipelineCacheHeaderVersionOne);
        if (size > MAX_DRIVER_FILE || size < initial) {
            LOG_WARNING(Render_Vulkan, "Ignoring driver cache with unexpected size {}", size);
            return false;
        }
        // Validate the prefix once. The second read only appends to the validated bytes.
        file_data.resize(initial);
        if (file.ReadBytes(file_data.data(), initial) != initial) {
            return false;
        }
        if (!legacy) {
            std::memcpy(&header, file_data.data(), sizeof(header));
            if (header.magic != DRIVER_CACHE_MAGIC || header.identity_size != driver_identity.size() ||
                std::memcmp(file_data.data() + sizeof(header), driver_identity.data(),
                            driver_identity.size()) != 0) {
                return false;
            }
        }
        if (!IsCacheValid(std::span<const u8>{file_data}.subspan(prefix), size - prefix)) {
            return false;
        }
        try {
            file_data.resize(size);
        } catch (const std::bad_alloc&) {
            return false;
        }
        const auto remaining = size - initial;
        return !remaining || file.ReadBytes(file_data.data() + initial, remaining) == remaining;
    };
    if (!read_file()) {
        if (!legacy && FileUtil::GetSize(path) > MAX_DRIVER_FILE) {
            std::scoped_lock lock{driver_cache_mutex};
            driver_cache_writable = false;
        }
        LOG_ERROR(Render_Vulkan, "Error reading pipeline cache");
        load_cache();
        return;
    }

    const auto driver_data = std::span<const u8>{file_data}.subspan(prefix);
    if (!legacy) {
        NoteDriverCacheUsed(path, header.used_at);
    } else if (WriteDriverCacheFile(cache_file_path, driver_data)) {
        // Keep the legacy file until the per-driver copy is committed.
        FileUtil::Delete(path);
        LOG_INFO(Render_Vulkan, "Migrated pipeline cache for title_id={:016X}", program_id);
    }

    LOG_INFO(Render_Vulkan, "Loading pipeline cache for title_id={:016X} with size {} KB",
             program_id, driver_data.size() / 1024);

    load_cache(driver_data);
}

void PipelineCache::SaveDriverPipelineDiskCache() {
    std::scoped_lock lock{driver_cache_mutex};

    // Save Vulkan pipeline cache
    if (!driver_cache_writable || GpuFault::Failed() || !Settings::values.use_disk_shader_cache ||
        !driver_pipeline_cache) {
        return;
    }

    // One file per title and driver
    const u64 program_id = GetProgramID();
    const std::string cache_file_path = GetDriverCachePath(program_id);

    // Megabytes to shared storage, which now and then takes many seconds: not when the file
    // holds it already. This is come by at every load of a save state and every exit, and
    // the cache grows with every pipeline that is new to it.
    const vk::Device device = instance.GetDevice();
    // The allocating Vulkan-Hpp overload retries on growth and can exceed the file
    // budget before we get a chance to check it. Skip an unstable snapshot instead.
    std::size_t size{};
    const auto read = [&](void* data) {
        const auto result = device.getPipelineCacheData(*driver_pipeline_cache, &size, data);
        if (result != vk::Result::eSuccess && result != vk::Result::eIncomplete) {
            GpuFault::Driver("pipeline cache read", static_cast<int>(result));
        }
        return result == vk::Result::eSuccess;
    };
    if (!read(nullptr) || !size || size > DriverPayloadLimit(driver_identity.size())) {
        return;
    }
    std::vector<u8> cache_data;
    try {
        cache_data.resize(size);
    } catch (const std::bad_alloc&) {
        // Only the optional host copy failed. Keep the previous file and live cache.
        return;
    }
    if (!read(cache_data.data()) || GpuFault::Failed() || size != cache_data.size()) {
        return;
    }
    const u64 hash = Common::ComputeHash64(cache_data.data(), cache_data.size());
    if (cache_data.size() == driver_cache_stored_size && hash == driver_cache_stored_hash) {
        LOG_INFO(Render_Vulkan, "The driver's pipeline cache is as stored ({} KB): not written",
                 cache_data.size() / 1024);
        return;
    }
    const auto write_start = std::chrono::steady_clock::now();
    if (!WriteDriverCacheFile(cache_file_path, cache_data)) {
        return;
    }
    // A title's first file for this driver: the files of drivers not used lately go
    if (driver_cache_stored_size == 0) {
        PruneDriverCaches(program_id);
    }
    LOG_INFO(Render_Vulkan,
             "The driver's pipeline cache written: {} KB (the file held {} KB) in {} ms",
             cache_data.size() / 1024, driver_cache_stored_size / 1024,
             std::chrono::duration_cast<std::chrono::milliseconds>(
                 std::chrono::steady_clock::now() - write_start)
                 .count());
    driver_cache_stored_size = cache_data.size();
    driver_cache_stored_hash = hash;
}

void PipelineCache::QueueDriverSave() {
    writer_active.store(true);
    GpuFault::QueueWork(driver_writer, "driver cache writer", [this] {
        SCOPE_EXIT({ writer_active.store(false); });
        SaveDriverPipelineDiskCache();
    });
}

void PipelineCache::SaveDriverPipelineDiskCacheWhenDue() {
    if (writer_active.load()) {
        return;
    }
    if (!curr_disk_cache || !disk_enabled || !Settings::values.use_disk_shader_cache) {
        return;
    }
    const auto first = first_unsaved_pipeline.load(std::memory_order_acquire);
    if (first == std::chrono::steady_clock::time_point{}) [[likely]] {
        // What the optimizer built since, once it has been done for a while, or once a good
        // number has gathered: a long list keeps it at work for a minute or two, and a session
        // the system ends in that time, as it ends most, would leave nothing of that work
        if (const u32 optimized = curr_disk_cache->TakeOptimizedPipelines(10000, 128))
            [[unlikely]] {
            LOG_INFO(Render_Vulkan,
                     "Storing the driver's pipeline cache with {} pipelines built in one piece",
                     optimized);
            QueueDriverSave();
        }
        return;
    }
    // Allow new pipelines from the same scene to accumulate before taking a snapshot.
    constexpr std::chrono::seconds SAVE_DELAY{10};
    if (std::chrono::steady_clock::now() - first < SAVE_DELAY) {
        return;
    }
    // Clear before enqueueing. A worker completing after this point starts a new batch.
    first_unsaved_pipeline.store({}, std::memory_order_release);
    LOG_INFO(Render_Vulkan, "Storing the driver's pipeline cache after new pipeline builds");
    QueueDriverSave();
}

void PipelineCache::LoadDiskCache(const std::atomic_bool& stop_loading,
                                  const VideoCore::DiskResourceLoadCallback& callback) {

    disk_caches.clear();
    curr_disk_cache =
        disk_caches.emplace_back(std::make_shared<ShaderDiskCache>(*this, GetProgramID()));

    curr_disk_cache->Init(stop_loading, callback);
}

void PipelineCache::SwitchDiskCache(u64 title_id, const std::atomic_bool& stop_loading,
                                    const VideoCore::DiskResourceLoadCallback& callback) {
    // NOTE: curr_disk_cache can be null if emulation restarted without calling
    // LoadDefaultDiskResources

    // Check if the current cache is for the specified TID.
    if (curr_disk_cache && curr_disk_cache->GetProgramID() == title_id) {
        return;
    }

    const auto found = std::ranges::find_if(disk_caches, [title_id](const auto& cache) {
        return cache->GetProgramID() == title_id;
    });
    std::shared_ptr<ShaderDiskCache> next;
    if (found != disk_caches.end()) {
        next = *found;
    } else {
        next = disk_caches.emplace_back(std::make_shared<ShaderDiskCache>(*this, title_id));
        next->Init(stop_loading, callback);
        // SwitchCache drained the previous work. Only Init can enqueue new builds here.
        shader_workers.WaitForRequests();
        pipeline_workers.WaitForRequests();
        urgent_pipeline_workers.WaitForRequests();
    }

    auto is_applet = [](u64 tid) {
        constexpr u32 APPLET_TID_HIGH = 0x00040030;
        return static_cast<u32>(tid >> 32) == APPLET_TID_HIGH;
    };

    const bool prev_applet = curr_disk_cache && is_applet(curr_disk_cache->GetProgramID());
    const bool new_applet = is_applet(title_id);
    curr_disk_cache = std::move(next);

    // Keep the first and current title. Leaving an applet retires other applets,
    // and returning to a game also retires other games.
    if (prev_applet || !new_applet) {
        std::erase_if(disk_caches, [&](const auto& cache) {
            return cache != disk_caches.front() && cache != curr_disk_cache &&
                   (!new_applet || is_applet(cache->GetProgramID()));
        });
    }
}

GraphicsPipeline* PipelineCache::FindPipeline(PipelineInfo& info, bool wait_built, bool for_draw) {
    MICROPROFILE_SCOPE(Vulkan_Bind);

    for (u32 i = 0; i < MAX_SHADER_STAGES; i++) {
        info.state.shader_ids[i] = shader_hashes[i];
    }

    // Most draws ask for the pipeline of the draw before them. Its state is at hand, and
    // comparing with it is less than hashing all of this one's and looking that up. Only a
    // pipeline that is built: one that is not has to be asked for, to get on with it.
    const bool same_as_before =
        current_pipeline != nullptr && current_pipeline_cache == curr_disk_cache.get() &&
        current_pipeline->IsDone() &&
        std::memcmp(&info.state, &current_info.state, sizeof(info.state)) == 0;
    GraphicsPipeline* const pipeline =
        same_as_before ? current_pipeline : curr_disk_cache->GetPipeline(info);
    if (!pipeline->IsDone() && !pipeline->TryBuild(wait_built, for_draw)) {
        return nullptr;
    }
    return pipeline;
}

void PipelineCache::BindFound(GraphicsPipeline* pipeline, const PipelineInfo& info,
                              const Bindings& bindings, u32 vertices) {
    const bool is_dirty = scheduler.IsStateDirty(StateFlags::Pipeline);
    const bool pipeline_dirty = (current_pipeline != pipeline) || is_dirty;
    switch_counts.draws++;
    switch_counts.blend_enabled += info.state.blending.blend_enable ? 1u : 0u;
    switch_counts.stencil_enabled += info.state.depth_stencil.stencil_test_enable ? 1u : 0u;
    if (pipeline_dirty) {
        const StaticPipelineInfo& was = last_bound_state;
        const StaticPipelineInfo& now = info.state;
        const bool same_vs = was.shader_ids[0] == now.shader_ids[0] &&
                             was.shader_ids[2] == now.shader_ids[2];
        const bool same_fs = was.shader_ids[1] == now.shader_ids[1];
        switch_counts.switches++;
        if (same_vs && same_fs) {
            switch_counts.same_shaders++;
            const auto differs = [](const auto& a, const auto& b) {
                return std::memcmp(&a, &b, sizeof(a)) != 0;
            };
            switch_counts.state_differs[0] += differs(was.blending, now.blending);
            switch_counts.state_differs[1] += differs(was.attachments, now.attachments);
            switch_counts.state_differs[2] += differs(was.vertex_layout, now.vertex_layout);
            switch_counts.state_differs[3] += differs(was.rasterization, now.rasterization);
            switch_counts.state_differs[4] += differs(was.depth_stencil, now.depth_stencil);
        } else if (same_vs) {
            switch_counts.new_fragment++;
        } else if (same_fs) {
            switch_counts.new_vertex++;
        } else {
            switch_counts.both_new++;
        }
        last_bound_state = info.state;
    }
    scheduler.Record([this, is_dirty, pipeline_dirty, pipeline, vertices,
                      current_dynamic = current_info.dynamic_info, dynamic = info.dynamic_info,
                      descriptor_sets = bindings.sets, offsets = bindings.offsets,
                      current_rasterization = current_info.state.rasterization,
                      current_depth_stencil = current_info.state.depth_stencil,
                      rasterization = info.state.rasterization,
                      depth_stencil = info.state.depth_stencil](vk::CommandBuffer cmdbuf) {
        if (dynamic.viewport != current_dynamic.viewport ||
            dynamic.depth_min != current_dynamic.depth_min ||
            dynamic.depth_max != current_dynamic.depth_max || is_dirty) {
            const vk::Viewport vk_viewport = {
                .x = dynamic.viewport.left,
                .y = dynamic.viewport.top,
                .width = dynamic.viewport.right - dynamic.viewport.left,
                .height = dynamic.viewport.bottom - dynamic.viewport.top,
                .minDepth = dynamic.depth_min,
                .maxDepth = dynamic.depth_max,
            };
            cmdbuf.setViewport(0, vk_viewport);
        }

        if (dynamic.scissor != current_dynamic.scissor || is_dirty) {
            const vk::Rect2D scissor = {
                .offset{
                    .x = static_cast<s32>(dynamic.scissor.left),
                    .y = static_cast<s32>(dynamic.scissor.bottom),
                },
                .extent{
                    .width = dynamic.scissor.GetWidth(),
                    .height = dynamic.scissor.GetHeight(),
                },
            };
            cmdbuf.setScissor(0, scissor);
        }

        if (dynamic.stencil_compare_mask != current_dynamic.stencil_compare_mask || is_dirty) {
            cmdbuf.setStencilCompareMask(vk::StencilFaceFlagBits::eFrontAndBack,
                                         dynamic.stencil_compare_mask);
        }

        if (dynamic.stencil_write_mask != current_dynamic.stencil_write_mask || is_dirty) {
            cmdbuf.setStencilWriteMask(vk::StencilFaceFlagBits::eFrontAndBack,
                                       dynamic.stencil_write_mask);
        }

        if (dynamic.stencil_reference != current_dynamic.stencil_reference || is_dirty) {
            cmdbuf.setStencilReference(vk::StencilFaceFlagBits::eFrontAndBack,
                                       dynamic.stencil_reference);
        }

        if (dynamic.blend_color != current_dynamic.blend_color || is_dirty) {
            const Common::Vec4f color = PicaToVK::ColorRGBA8(dynamic.blend_color);
            cmdbuf.setBlendConstants(color.AsArray());
        }

        if (instance.IsExtendedDynamicStateSupported()) {
            const bool needs_flip =
                rasterization.flip_viewport != current_rasterization.flip_viewport;
            if (rasterization.cull_mode != current_rasterization.cull_mode || needs_flip ||
                is_dirty) {
                cmdbuf.setCullModeEXT(
                    PicaToVK::CullMode(rasterization.cull_mode, rasterization.flip_viewport));
                cmdbuf.setFrontFaceEXT(PicaToVK::FrontFace(rasterization.cull_mode));
            }

            if (depth_stencil.depth_compare_op != current_depth_stencil.depth_compare_op ||
                is_dirty) {
                cmdbuf.setDepthCompareOpEXT(PicaToVK::CompareFunc(depth_stencil.depth_compare_op));
            }

            if (depth_stencil.depth_test_enable != current_depth_stencil.depth_test_enable ||
                is_dirty) {
                cmdbuf.setDepthTestEnableEXT(depth_stencil.depth_test_enable);
            }

            if (depth_stencil.depth_write_enable != current_depth_stencil.depth_write_enable ||
                is_dirty) {
                cmdbuf.setDepthWriteEnableEXT(depth_stencil.depth_write_enable);
            }

            if (rasterization.topology != current_rasterization.topology || is_dirty) {
                cmdbuf.setPrimitiveTopologyEXT(PicaToVK::PrimitiveTopology(rasterization.topology));
            }

            if (depth_stencil.stencil_test_enable != current_depth_stencil.stencil_test_enable ||
                is_dirty) {
                cmdbuf.setStencilTestEnableEXT(depth_stencil.stencil_test_enable);
            }

            if (depth_stencil.stencil_fail_op != current_depth_stencil.stencil_fail_op ||
                depth_stencil.stencil_pass_op != current_depth_stencil.stencil_pass_op ||
                depth_stencil.stencil_depth_fail_op !=
                    current_depth_stencil.stencil_depth_fail_op ||
                depth_stencil.stencil_compare_op != current_depth_stencil.stencil_compare_op ||
                is_dirty) {
                cmdbuf.setStencilOpEXT(vk::StencilFaceFlagBits::eFrontAndBack,
                                       PicaToVK::StencilOp(depth_stencil.stencil_fail_op),
                                       PicaToVK::StencilOp(depth_stencil.stencil_pass_op),
                                       PicaToVK::StencilOp(depth_stencil.stencil_depth_fail_op),
                                       PicaToVK::CompareFunc(depth_stencil.stencil_compare_op));
            }
        }

        if (pipeline_dirty) {
            if (!pipeline->IsDone()) {
                CITRA_TRACE_SCOPE("Vulkan::WaitPipeline");
                CITRA_HITCH_SCOPE_ANY_THREAD(ShaderCompile);
                const auto start = std::chrono::steady_clock::now();
                const bool built_here = pipeline->BuildNowOrWait();
                const std::chrono::duration<double, std::milli> waited =
                    std::chrono::steady_clock::now() - start;
#ifdef GP_PERFLAB
                VideoCore::PerfLab::stats.Record(&VideoCore::PerfLab::Window::wait,
                    std::chrono::duration_cast<VideoCore::PerfLab::Us>(waited));
#endif
                if (waited.count() >= 4.0) {
                    LOG_INFO(Render_Vulkan,
                             "A draw of {} vertices waited {:.1f} ms for its pipeline ({})",
                             vertices, waited.count(),
                             built_here ? "built on the render thread" : "a worker had it");
                }
            }
            GpuFault::Check();
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline->Handle());
        }

        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *pipeline_layout, 0,
                                  descriptor_sets, offsets);
    });

    current_info = info;
    current_pipeline = pipeline;
    current_pipeline_cache = curr_disk_cache.get();
    scheduler.MarkStateNonDirty(StateFlags::Pipeline | StateFlags::DescriptorSets);
}

ExtraVSConfig PipelineCache::CalcExtraConfig(const PicaVSConfig& config) {
    auto res = ExtraVSConfig();

    // Enable the geometry-shader only if we are actually doing per-fragment lighting
    // and care about proper quaternions. Otherwise just use standard vertex+fragment shaders.
    // We also don't need the geometry shader if we have the barycentric extension.
    const bool use_geometry_shader = instance.UseGeometryShaders() &&
                                     !config.state.lighting_disable &&
                                     !instance.IsFragmentShaderBarycentricSupported();

    res.use_clip_planes = instance.IsShaderClipDistanceSupported();
    res.use_geometry_shader = use_geometry_shader;
    res.sanitize_mul = profile.enable_accurate_mul;
    res.precise_math = profile.vk_precise_math;
    res.separable_shader = true;
    res.use_tangent_basis =
        !instance.UseGeometryShaders() && !instance.IsFragmentShaderBarycentricSupported();
    res.load_flags.fill(AttribLoadFlags::Float);

    for (u32 i = 0; i < config.state.used_input_vertex_attributes; i++) {
        const auto& attr = config.state.input_vertex_attributes[i];
        const u32 location = attr.location;
        const Pica::PipelineRegs::VertexAttributeFormat type =
            static_cast<Pica::PipelineRegs::VertexAttributeFormat>(attr.type);
        const FormatTraits& traits = instance.GetTraits(type, attr.size);
        AttribLoadFlags& flags = res.load_flags[location];

        if (traits.needs_conversion) {
            flags = MakeAttribLoadFlag(type);
        }
        if (traits.needs_emulation) {
            flags |= AttribLoadFlags::ZeroW;
        }
    }

    return res;
}

PipelineCache::VertexShaderUse PipelineCache::UseProgrammableVertexShader(
    const Pica::RegsInternal& regs, Pica::ShaderSetup& setup, const VertexLayout& layout,
    bool wide_top_screen, bool in_background) {

    bool pending = false;
    auto res = curr_disk_cache->UseProgrammableVertexShader(regs, setup, layout, wide_top_screen,
                                                            in_background, pending);

    if (res.has_value()) {
        current_shaders[ProgramType::VS] = (*res).second;
        shader_hashes[ProgramType::VS] = (*res).first;
        return VertexShaderUse::Usable;
    }

    return pending ? VertexShaderUse::Pending : VertexShaderUse::Unusable;
}

void PipelineCache::UseTrivialVertexShader(bool wide_top_screen) {
    current_shaders[ProgramType::VS] =
        wide_top_screen ? &wide_trivial_vertex_shader : &trivial_vertex_shader;
    shader_hashes[ProgramType::VS] =
        wide_top_screen ? WIDE_TRIVIAL_VERTEX_SHADER : TRIVIAL_VERTEX_SHADER;
}

bool PipelineCache::UseFixedGeometryShader(const Pica::RegsInternal& regs) {

    auto res = curr_disk_cache->UseFixedGeometryShader(regs);

    if (res.has_value()) {
        current_shaders[ProgramType::GS] = (*res).second;
        shader_hashes[ProgramType::GS] = (*res).first;
        return true;
    }

    return false;
}

void PipelineCache::UseTrivialGeometryShader() {
    current_shaders[ProgramType::GS] = nullptr;
    shader_hashes[ProgramType::GS] = 0;
}

void PipelineCache::UseFragmentShader(const Pica::RegsInternal& regs,
                                      const Pica::Shader::UserConfig& user,
                                      bool depth_from_viewport, bool host_scissor,
                                      bool color_unused, u32 rows_from_top, u32 flat_zero,
                                      u32 flat_one, u32 own_pixel, u8 ui_hd) {

    auto res = curr_disk_cache->UseFragmentShader(regs, user, depth_from_viewport, host_scissor,
                                                  color_unused, rows_from_top, flat_zero, flat_one,
                                                  own_pixel, ui_hd);

    if (res.has_value()) {
        current_shaders[ProgramType::FS] = (*res).second;
        shader_hashes[ProgramType::FS] = (*res).first;
    }
}

void PipelineCache::QueryBlendEmulation(const Pica::RegsInternal& regs, bool& rgb_emulation,
                                        bool& alpha_emulation) const {
    Pica::Shader::FramebufferConfig framebuffer_config{regs};
    framebuffer_config.ApplyProfile(profile);
    rgb_emulation = framebuffer_config.requested_rgb_blend.RequiresMinMaxEmulation();
    alpha_emulation = framebuffer_config.requested_alpha_blend.RequiresMinMaxEmulation();
}

// The first read only contains the fixed header. Compare its declared length
// with the entire Vulkan payload, excluding our per-driver file prefix.
bool PipelineCache::IsCacheValid(std::span<const u8> data, std::size_t payload_size) const {
    if (data.size() < sizeof(vk::PipelineCacheHeaderVersionOne)) {
        LOG_ERROR(Render_Vulkan, "Pipeline cache failed validation: Invalid header");
        return false;
    }

    vk::PipelineCacheHeaderVersionOne header;
    std::memcpy(&header, data.data(), sizeof(header));
    if (header.headerSize < sizeof(header) || header.headerSize > payload_size) {
        LOG_ERROR(Render_Vulkan, "Pipeline cache failed validation: Invalid header length");
        return false;
    }

    if (header.headerVersion != vk::PipelineCacheHeaderVersion::eOne) {
        LOG_ERROR(Render_Vulkan, "Pipeline cache failed validation: Invalid header version");
        return false;
    }

    if (u32 vendor_id = instance.GetVendorID(); header.vendorID != vendor_id) {
        LOG_ERROR(
            Render_Vulkan,
            "Pipeline cache failed validation: Incorrect vendor ID (file: {:#X}, device: {:#X})",
            header.vendorID, vendor_id);
        return false;
    }

    if (u32 device_id = instance.GetDeviceID(); header.deviceID != device_id) {
        LOG_ERROR(
            Render_Vulkan,
            "Pipeline cache failed validation: Incorrect device ID (file: {:#X}, device: {:#X})",
            header.deviceID, device_id);
        return false;
    }

    if (header.pipelineCacheUUID != instance.GetPipelineCacheUUID()) {
        LOG_ERROR(Render_Vulkan, "Pipeline cache failed validation: Incorrect UUID");
        return false;
    }

    return true;
}

bool PipelineCache::EnsureDirectories() const {
    const auto create_dir = [](const std::string& dir) {
        if (!FileUtil::CreateDir(dir)) {
            LOG_ERROR(Render_Vulkan, "Failed to create directory={}", dir);
            return false;
        }

        return true;
    };

    return create_dir(FileUtil::GetUserPath(FileUtil::UserPath::ShaderDir)) &&
           create_dir(GetVulkanDir()) && create_dir(GetPipelineCacheDir()) &&
           create_dir(GetTransferableDir());
}

std::string PipelineCache::GetVulkanDir() const {
    return AppStorage::VulkanDir();
}

std::string PipelineCache::GetPipelineCacheDir() const {
    return GetVulkanDir() + "pipeline" + DIR_SEP;
}

std::string PipelineCache::GetTransferableDir() const {
    return GetVulkanDir() + DIR_SEP + "transferable";
}

} // namespace Vulkan
