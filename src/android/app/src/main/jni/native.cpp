// Copyright 2019-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include "common/android_session.h"
#include "common/gpu_fault.h"
#include "common/gp_driver_status.h"
#include <algorithm>
#include <chrono>
#include <codecvt>
#include <optional>
#include <thread>
#include <dlfcn.h>

#include <android/api-level.h>
#include <android/native_window_jni.h>
#include <core/hw/aes/key.h>
#include <core/loader/smdh.h>
#include <core/system_titles.h>

#include <core/hle/service/cfg/cfg.h>
#include "audio_core/dsp_interface.h"
#include "common/arch.h"
#include "common/checked.h"

#if CITRA_ARCH(arm64)
#include "common/aarch64/cpu_detect.h"
#elif CITRA_ARCH(x86_64)
#include "common/x64/cpu_detect.h"
#endif

#include "common/app_storage.h"
#include "common/common_paths.h"
#include "common/diagnostics.h"
#include "common/dynamic_library.h"
#include "common/file_derived.h"
#include "common/file_util.h"
#include "common/hitch_tracker.h"
#include "common/logging/backend.h"
#include "common/logging/log.h"
#include "common/microprofile.h"
#include "common/play_time_manager.h"
#include "common/scm_rev.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/string_util.h"
#include "common/thread.h"
#include "common/trace_markers.h"
#include "core/core.h"
#include "core/running_title.h"
#include "launch_control.h"
#include "launch_surfaces.h"
#include "core/file_sys/bundled_mods.h"
#include "core/heuristics/run_ahead_policy.h"
#include "core/frontend/applets/default_applets.h"
#include "core/frontend/camera/factory.h"
#include "core/frontend/gp_bezel.h"
#include "core/hle/service/am/am.h"
#include "core/hle/service/am/install_transaction.h"
#include "core/hle/service/apt/bcfnt/font_override.h"
#include "core/hle/service/fs/archive.h"
#include "core/hle/service/nfc/nfc.h"
#include "core/hw/unique_data.h"
#include "core/loader/loader.h"
#include "core/savestate.h"
#include "core/system_titles.h"
#include "jni/android_common/android_common.h"
#include "jni/applets/mii_selector.h"
#include "jni/applets/swkbd.h"
#include "jni/camera/ndk_camera.h"
#include "jni/camera/still_image_camera.h"
#include "common/rf_render_compat.h"
#include "jni/config.h"
#include "jni/driver_probe.h"
#include "network/announce_multiplayer_session.h"

#ifdef ENABLE_OPENGL
#include "jni/emu_window/emu_window_gl.h"
#endif

#ifdef ENABLE_VULKAN
#include "jni/emu_window/emu_window_vk.h"
#if CITRA_ARCH(arm64)
#include <adrenotools/driver.h>
#endif
#endif

#include "common/android_utils.h"
#include "jni/id_cache.h"
#include "jni/input_manager.h"
#include "jni/ndk_motion.h"
#include "multiplayer.h"
#include "video_core/debug_utils/debug_utils.h"
#include "video_core/gpu.h"
#include "video_core/renderer_vulkan/ui_hd.h"
#include "video_core/post_processing.h"

#ifdef ENABLE_VULKAN
namespace Vulkan {
void SetDisplayRefreshRates(f32 active_hz, f32 max_supported_hz, bool is_secondary = false);
}
#endif
#include "video_core/renderer_base.h"

namespace {

using Surfaces = LaunchSurfaces<ANativeWindow>;
Surfaces surfaces;
Surfaces::Snapshot attached;

enum class CompressionStatus : jint {
    Success = 0,
    Compress_Unsupported = 1,
    Compress_AlreadyCompressed = 2,
    Compress_Failed = 3,
    Decompress_Unsupported = 4,
    Decompress_NotCompressed = 5,
    Decompress_Failed = 6,
    Installed_Application = 7,
};

std::mutex vulkan_library_mutex;
std::shared_ptr<Common::DynamicLibrary> vulkan_library{};
std::unique_ptr<EmuWindow_Android> window;
std::unique_ptr<EmuWindow_Android> secondary_window;

std::unique_ptr<PlayTime::PlayTimeManager> play_time_manager;
std::mutex play_time_mutex;

// The emulation worker serializes titles. Joining the timer can flush the database,
// so keep that work out of Activity callbacks, including surface replacement.
static void SetPlayTimeRunning(u64 title, bool running) {
    std::scoped_lock lock{play_time_mutex};
    if (!play_time_manager || !title) {
        return;
    }
    if (running) {
        play_time_manager->SetProgramId(title);
        play_time_manager->Start();
    } else {
        play_time_manager->Stop();
    }
}

LaunchControl launches;
auto& stop_run = launches.stopped;
struct LaunchCancelled {};
static std::mutex title_gate;
static std::mutex publication_gate;
static std::atomic_uint game_requests{};
static std::string cia_journal;
// Mutated only while holding title_gate and publication_gate, in that order.
static bool cia_recovery_needed{};
static u64 pending_title{};

static bool RecoverTitles() {
    using Transaction = Service::AM::InstallTransaction;
    cia_recovery_needed = !Transaction::Recover(cia_journal);
    pending_title = cia_recovery_needed ? Transaction::PendingTitle(cia_journal) : 0;
    if (pending_title && Service::AM::GetTitleMediaType(pending_title) != Service::FS::MediaType::SDMC)
        pending_title = 0;
    return !cia_recovery_needed;
}
std::atomic<bool> pause_emulation{false};

std::mutex paused_mutex;
std::atomic_bool state_requests_ready{};
std::mutex running_mutex;
std::condition_variable running_cv;

// The UI owns the requested surfaces. While detached, the worker alone owns
// attached and the two windows. A snapshot pins both native references without
// holding this mutex across file I/O, driver creation, or shutdown.
std::recursive_mutex surface_mutex;
// Publish and retire under both locks. A touch-up must never be dropped just
// because the GL presenter is holding the surface mutex.
std::mutex touch_mutex;
std::condition_variable_any surface_cv;

std::mutex cartridge_mutex;
std::string inserted_cartridge;
bool creating_secondary{};
std::atomic_bool settings_requested{};
std::mutex config_queue_mutex;
std::unique_ptr<Config> queued_config;
std::atomic_bool apply_services{};
struct UpscalingPreview {
    u64 title;
    Settings::ScreenUpscaling mode;
    u32 sharpness;
    bool bottom;
    u32 output;
    bool supersampling;
    jint resolution_quarters;

    void Apply() const {
        std::scoped_lock lock{AndroidSession::config_mutex};
        Settings::values.screen_upscaling = mode;
        Settings::values.screen_upscaling_sharpness = sharpness;
        Settings::values.screen_upscaling_bottom = bottom;
        Settings::values.output_resolution = output;
        Settings::values.screen_supersampling = supersampling;
        if (resolution_quarters == 0 || (resolution_quarters >= 4 && resolution_quarters <= 72)) {
            Settings::values.resolution_factor = resolution_quarters * 0.25f;
        }
    }
};
std::optional<UpscalingPreview> queued_preview;
struct LatencyPreview {
    u64 title;
    Settings::LatencyMode mode;
    int frames;
};
std::optional<LatencyPreview> queued_latency;
u64 queued_title{};
std::optional<bool> pending_portrait;

// OpenGL only: presents each frame as soon as the emulation thread has drawn it.
std::jthread present_thread;

// Android Multiplayer which can be initialized with parameters
std::unique_ptr<AndroidMultiplayer> multiplayer{nullptr};
std::shared_ptr<Network::AnnounceMultiplayerSession> announce_multiplayer_session;

} // Anonymous namespace

static jobject ToJavaCoreError(Core::System::ResultStatus result) {
    static const std::map<Core::System::ResultStatus, const char*> CoreErrorNameMap{
        {Core::System::ResultStatus::ErrorSystemFiles, "ErrorSystemFiles"},
        {Core::System::ResultStatus::ErrorSavestate, "ErrorSavestate"},
        {Core::System::ResultStatus::ErrorArticDisconnected, "ErrorArticDisconnected"},
        {Core::System::ResultStatus::ErrorN3DSApplication, "ErrorN3DSApplication"},
        {Core::System::ResultStatus::ErrorCoreExceptionRaised, "ErrorCoreExceptionRaised"},
        {Core::System::ResultStatus::ErrorSavestateBuildMismatch, "ErrorSavestateBuildMismatch"},
        {Core::System::ResultStatus::ErrorShaderCacheCrash, "ErrorShaderCacheCrash"},
        {Core::System::ResultStatus::ErrorSavestateUnrecoverable, "ErrorSavestateUnrecoverable"},
        {Core::System::ResultStatus::ErrorUnknown, "ErrorUnknown"},
    };

    const auto name = CoreErrorNameMap.count(result) ? CoreErrorNameMap.at(result) : "ErrorUnknown";

    JNIEnv* env = IDCache::GetEnvForThread();
    const jclass core_error_class = IDCache::GetCoreErrorClass();
    return env->GetStaticObjectField(
        core_error_class, env->GetStaticFieldID(core_error_class, name,
                                                "Lorg/citra/citra_emu/NativeLibrary$CoreError;"));
}

static bool HandleCoreError(LaunchControl::Ticket ticket, Core::System::ResultStatus result,
                            const std::string& details) {
    JNIEnv* env = IDCache::GetEnvForThread();
    return env->CallStaticBooleanMethod(IDCache::GetNativeLibraryClass(), IDCache::GetOnCoreError(),
                                        static_cast<jlong>(ticket), ToJavaCoreError(result),
                                        env->NewStringUTF(details.c_str())) != JNI_FALSE;
}

static void LoadDiskCacheProgress(LaunchControl::Ticket ticket, VideoCore::LoadCallbackStage stage,
                                  int progress, int max, const std::string& object) {
    if (!launches.Current(ticket)) {
        return;
    }
    JNIEnv* env = IDCache::GetEnvForThread();
    jstring j_object = env->NewStringUTF(object.c_str());
    env->CallStaticVoidMethod(IDCache::GetDiskCacheProgressClass(),
                              IDCache::GetDiskCacheLoadProgress(), static_cast<jlong>(ticket),
                              IDCache::GetJavaLoadCallbackStage(stage), static_cast<jint>(progress),
                              static_cast<jint>(max), j_object);
    env->DeleteLocalRef(j_object);
}

static Camera::NDK::Factory* g_ndk_factory{};

static void PresentLoop(std::stop_token stop_token) {
    Common::SetCurrentThreadName("GLPresent");
    while (!stop_token.stop_requested()) {
        if (!window->WaitForFrame(std::chrono::milliseconds(100))) {
            continue;
        }
        std::scoped_lock lock(surface_mutex);
        if (surfaces.detached || stop_run || pause_emulation) {
            continue;
        }
        window->TryPresenting();
        if (secondary_window && secondary_window->IsVisible()) {
            secondary_window->TryPresenting();
        }
    }
    window->StopPresenting();
    window->DonePresenting();
    if (secondary_window) {
        secondary_window->StopPresenting();
        secondary_window->DonePresenting();
    }
}

// The previous snapshot stays alive until both windows have stopped using it.
// During boot no UI callback touches window or the partially initialized GPU.
static void ApplySurfaces(Surfaces::Snapshot next, bool notify) {
    const auto update = [notify](EmuWindow_Android& target, ANativeWindow* surface, bool second) {
        if (target.OnSurfaceChanged(surface) && surface && notify) {
            auto& system = Core::System::GetInstance();
            if (system.IsPoweredOn()) {
                system.GPU().Renderer().NotifySurfaceChanged(second);
            }
        }
    };
    if (next.main_changed && window) {
        update(*window, next.main.get(), false);
    }
    if (secondary_window) {
        if (next.secondary_changed) {
            update(*secondary_window, next.secondary.get(), true);
        }
        secondary_window->SetVisible(next.shown && next.secondary);
    }
    attached = std::move(next);
}

// Caller holds surface_mutex. While detached or constructing the first presenter,
// keep the requested handles dirty and leave the attached handles pinned.
static void PublishWindowChanges() {
    auto& system = Core::System::GetInstance();
    if (surfaces.detached || creating_secondary || !system.IsPoweredOn()) {
        return;
    }
    ApplySurfaces(surfaces.Take(), true);
    if (pending_portrait) {
        system.GPU().Renderer().UpdateCurrentFramebufferLayout(*pending_portrait);
        pending_portrait.reset();
    }
}

bool AndroidSession::Stopped() {
    return stop_run;
}

bool AndroidSession::PresentationInterrupted() {
    return stop_run || surfaces.detached;
}

void AndroidSession::RequestSettingsUpdate(bool layout) {
    if (layout) {
        std::scoped_lock lock{surface_mutex};
        pending_portrait = false;
        PublishWindowChanges();
    }
    apply_services = true;
    settings_requested.store(true, std::memory_order_release);
}

bool AndroidSession::BeginSecondaryCreation() {
    std::scoped_lock lock{surface_mutex};
    if (surfaces.detached || creating_secondary || !attached.secondary || !attached.shown) {
        return false;
    }
    creating_secondary = true;
    return true;
}

void AndroidSession::EndSecondaryCreation() {
    std::scoped_lock lock{surface_mutex};
    creating_secondary = false;
    PublishWindowChanges();
}

static void RefreshLaunchSurfaces(LaunchControl::Ticket ticket, bool publish) {
    std::unique_lock lock{surface_mutex};
    for (;;) {
        if (!launches.WaitForSurface(ticket, surface_cv, lock, [] { return surfaces.Ready(false); })) {
            throw LaunchCancelled{};
        }
        auto next = surfaces.Take();
        if (!next.main_changed && !next.secondary_changed && next.shown == attached.shown) {
            // Transfer ownership only after draining changes made during the last update.
            if (publish) {
                if (pending_portrait) {
                    Core::System::GetInstance().GPU().Renderer().UpdateCurrentFramebufferLayout(
                        *pending_portrait);
                    pending_portrait.reset();
                }
                std::scoped_lock touch{touch_mutex};
                surfaces.detached = false;
            }
            return;
        }
        lock.unlock();
        ApplySurfaces(std::move(next), publish);
        lock.lock();
    }
}

static void DetachWindows() {
    std::scoped_lock lock{surface_mutex, touch_mutex};
    surfaces.detached = true;
}

static void TryShutdown() {
    DetachWindows();
    SCOPE_EXIT({ attached = {}; });
    if (present_thread.joinable()) {
        present_thread.request_stop();
        present_thread.join();
    }

    if (!window) {
        return;
    }

    window->DoneCurrent();
    if (secondary_window) {
        secondary_window->DoneCurrent();
    }

    Core::System& system{Core::System::GetInstance()};

    system.Shutdown();

    window.reset();
    secondary_window.reset();

    InputManager::Shutdown();
    MicroProfileShutdown();
}

static bool CheckMicPermission() {
    return IDCache::GetEnvForThread()->CallStaticBooleanMethod(IDCache::GetNativeLibraryClass(),
                                                               IDCache::GetRequestMicPermission());
}

static void WakeStoppedLaunch() {
    pause_emulation = false;
    running_cv.notify_all();
    surface_cv.notify_all();
}

// Called on the font worker, never from a fragment or a UI callback.
std::vector<u8> Vulkan::UiHd::DrawGlyphs(const std::u16string& text, int width, int height,
                                           bool fitted) {
    auto* env = IDCache::GetEnvForThread();
    if (!env)
        return {};
    const auto cls = IDCache::GetNativeLibraryClass();
    const auto method = env->GetStaticMethodID(cls, "drawHdGlyphs", "(Ljava/lang/String;IIZ)[B");
    auto input = method ? env->NewString(reinterpret_cast<const jchar*>(text.data()),
                                        static_cast<jsize>(text.size())) : nullptr;
    auto result = input ? static_cast<jbyteArray>(env->CallStaticObjectMethod(
                              cls, method, input, width, height, static_cast<jboolean>(fitted))) : nullptr;
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        result = nullptr;
    }
    env->DeleteLocalRef(input);
    if (!result)
        return {};
    SCOPE_EXIT({ env->DeleteLocalRef(result); });
    const jsize length = env->GetArrayLength(result);
    if (length != static_cast<jsize>(((text.size() + 31) / 32) * 32 * width * height))
        return {};
    std::vector<u8> pixels(length);
    env->GetByteArrayRegion(result, 0, length, reinterpret_cast<jbyte*>(pixels.data()));
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return {};
    }
    return pixels;
}

namespace Font1 = Service::APT::FontOverride;

static Font1::Bytes PrepareFont(JNIEnv* env, jbyteArray bytes) {
    if (!bytes)
        return {};
    const auto length = env->GetArrayLength(bytes);
    if (length <= 0 || static_cast<size_t>(length) > Font1::Capacity)
        return {};
    Font1::Bytes data;
    data.reserve(length + Font1::Header);
    data.resize(length);
    env->GetByteArrayRegion(bytes, 0, length, reinterpret_cast<jbyte*>(data.data()));
    return Font1::Prepare(std::move(data));
}

static Font1::Bytes ReadFont(bool imported) {
    const auto started = std::chrono::steady_clock::now();
    auto* env = IDCache::GetEnvForThread();
    const auto cls = IDCache::GetNativeLibraryClass();
    const auto method = env->GetStaticMethodID(cls, "readSharedFont", "(Z)[B");
    auto bytes = method ? static_cast<jbyteArray>(env->CallStaticObjectMethod(cls, method, imported))
                        : nullptr;
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return {};
    }
    auto font = PrepareFont(env, bytes);
    env->DeleteLocalRef(bytes);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    LOG_INFO(Frontend, "[Font1] read={} bytes={} us={}", imported ? "imported" : "bundled-zh",
             font.size(), std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
    if (font.empty())
        LOG_WARNING(Frontend, "[Font1] {} unavailable, trying fallback",
                    imported ? "imported font" : "bundled font");
    return font;
}

static Font1::Bytes ReadGameProfile(std::uint64_t id, int region, Font1::Choice& choice) {
    auto* env = IDCache::GetEnvForThread();
    const auto cls = IDCache::GetNativeLibraryClass();
    const auto method = env->GetStaticMethodID(cls, "gameFontMode", "(J)I");
    const auto mode = method ? env->CallStaticIntMethod(cls, method, static_cast<jlong>(id)) : -1;
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return {};
    }
    if (mode < 0) return {}; // No profile. Preserve existing per-game Font1 choices.
    if (mode <= 2) {
        choice = {mode, true};
        return {};
    }
    if (mode == 3) {
        const auto read = env->GetStaticMethodID(cls, "readGameFont", "(JI)[B");
        auto bytes = read ? static_cast<jbyteArray>(env->CallStaticObjectMethod(
                                cls, read, static_cast<jlong>(id), static_cast<jint>(region)))
                          : nullptr;
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        } else if (bytes) {
            auto font = PrepareFont(env, bytes);
            env->DeleteLocalRef(bytes);
            if (!font.empty()) return font;
        }
        LOG_WARNING(Frontend, "[Font2] Missing or invalid pack for {:016X}, using global font", id);
    }
    choice = Config::SharedFontForJump(0);
    return {};
}

void AndroidSession::ReloadSettings() {
    const auto title = Core::running_title_id.load();
    auto parsed = std::make_unique<Config>(title);
    std::unique_lock idle{running_mutex, std::try_to_lock};
    if (title != Core::running_title_id.load())
        return;
    if (idle) {
        parsed->ReadValues();
        if (multiplayer)
            multiplayer->UpdateCredentials();
        return;
    }
    std::scoped_lock queue{config_queue_mutex};
    queued_preview.reset();
    queued_latency.reset();
    queued_title = title;
    queued_config = std::move(parsed);
    RequestSettingsUpdate();
}

static void ApplyQueuedSettings(Core::System& system) {
    std::unique_ptr<Config> parsed;
    std::optional<UpscalingPreview> preview;
    std::optional<LatencyPreview> latency;
    bool refresh_services;
    {
        std::scoped_lock queue{config_queue_mutex};
        const auto title = Core::running_title_id.load();
        refresh_services = apply_services.exchange(false);
        parsed = std::move(queued_config);
        if (parsed && queued_title != title)
            parsed.reset();
        latency = std::exchange(queued_latency, std::nullopt);
        if (latency && latency->title != title)
            latency.reset();
        preview = std::exchange(queued_preview, std::nullopt);
        if (preview && preview->title != title)
            preview.reset();
    }
    if (!system.IsPoweredOn())
        return;
    if (parsed || preview || latency)
        system.GPU().WaitIdle();
    if (parsed) {
        {
            std::scoped_lock lock{surface_mutex};
            parsed->ReadValues(true);
            pending_portrait = AndroidUtils::IsPortraitMode();
            PublishWindowChanges();
        }
        if (multiplayer)
            multiplayer->UpdateCredentials();
    }
    if (latency) {
        std::scoped_lock lock{AndroidSession::config_mutex};
        Config::ApplyLatencyMode(latency->mode, true);
        Settings::values.run_ahead_frames = latency->frames;
    }
    // A slider change newer than a paused layout reload wins. A preview
    // alone must not reinitialize input and audio on every slider event.
    if (preview) {
        preview->Apply();
        system.GPU().Renderer().NotifyScreenChanged();
    }
    if (refresh_services)
        system.ApplySettings();
}

static Core::System::ResultStatus RunCitra(const std::string& filepath, LaunchControl::Ticket ticket,
                                           int startup_slot, u64 expected_state, jint& diagnostic,
                                           std::vector<std::string> external_content) {
    Common::Checked::SetRole(Common::Checked::Role::Emulation);
    // Citra core only supports a single running instance
    std::scoped_lock lock(running_mutex);

    LOG_INFO(Frontend, "Azahar starting...");

    MicroProfileOnThreadCreate("EmuThread");

    if (filepath.empty()) {
        LOG_CRITICAL(Frontend, "Failed to load ROM: No ROM specified");
        return Core::System::ResultStatus::ErrorLoader;
    }

    Core::System& system{Core::System::GetInstance()};

    SCOPE_EXIT({ system.EjectCartridge(); });
    std::string cartridge;
    {
        std::scoped_lock guard{cartridge_mutex};
        cartridge = inserted_cartridge;
    }
    if (!cartridge.empty()) {
        system.InsertCartridge(cartridge);
    }

    const auto launch_start = std::chrono::steady_clock::now();
    const auto secondary_deadline = launch_start + std::chrono::seconds(2);

    // Load game-specific settings overlay if available
    u64 program_id{};
    FileUtil::SetCurrentRomPath(filepath);
    auto app_loader = Loader::GetLoader(filepath);
    if (app_loader) {
        const auto status = app_loader->ReadProgramId(program_id);
        if (pending_title && (status != Loader::ResultStatus::Success ||
                              !Service::AM::InstallTransaction::UnrelatedGame(pending_title, program_id)))
            return Core::System::ResultStatus::ErrorLoader;
        if (status == Loader::ResultStatus::Success && !external_content.empty()) {
            app_loader->SetExternalContent(std::move(external_content));
        }
    } else if (pending_title) {
        return Core::System::ResultStatus::ErrorLoader;
    }

    // Forces a config reload on game boot, if the user changed settings in the UI
    {
        std::scoped_lock queue{config_queue_mutex};
        queued_config.reset();
        queued_preview.reset();
        queued_latency.reset();
        apply_services = false;
        settings_requested = false;
    }
    Config game_config(program_id);
    game_config.ReadValues();
    game_config.ApplyDrawSettings();
    const auto font_source = game_config.SharedFontSource();
    LOG_INFO(Frontend, "[Font1] title={:016X} requested={} per_title={}", program_id,
             font_source.source, font_source.per_title);
    Font1::session = {program_id, font_source, ReadFont, Config::SharedFontForJump, ReadGameProfile};
    SCOPE_EXIT({ Font1::session = {}; });
    LOG_INFO(HW_GPU, "[RF-Draw] title={:016X} keep_twin={} keep_all={}", program_id,
             RFCompat::KeepTwin(), RFCompat::KeepDraws());
    system.ApplySettings();
    Settings::LogSettings();

    SCOPE_EXIT({
        state_requests_ready = false;
        stop_run = true;
        TryShutdown();
    });
    {
        std::unique_lock lock{surface_mutex};
        if (!launches.WaitForSurface(ticket, surface_cv, lock,
                                     [] { return surfaces.Ready(true); }, secondary_deadline) ||
            !launches.WaitForSurface(ticket, surface_cv, lock, [] { return surfaces.Ready(false); })) {
            return Core::System::ResultStatus::Success;
        }
        attached = surfaces.Take();
    }
    const auto s_surface = attached.main.get();
    const auto s_secondary_surface = attached.secondary.get();
    // Both windows retain the same driver even if another activity changes the selection.
#ifdef ENABLE_VULKAN
    const auto session_driver = [] {
        std::scoped_lock lock{vulkan_library_mutex};
        return vulkan_library;
    }();
#endif
    bool opengl_windows = false;
    const auto api = Settings::GetWorkingGraphicsAPI();
    switch (api) {
    default:
        // Fall back to the first compiled backend, preferring OpenGL as before.
        LOG_CRITICAL(Frontend, "Unsupported graphics API {}, using available default", api);
        [[fallthrough]];
#ifdef ENABLE_OPENGL
    case Settings::GraphicsAPI::OpenGL:
        window = std::make_unique<EmuWindow_Android_OpenGL>(system, s_surface, false);
        secondary_window = std::make_unique<EmuWindow_Android_OpenGL>(
            system, s_secondary_surface, true, window->GetEGLContext());
        opengl_windows = true;
        break;
#endif
#ifdef ENABLE_VULKAN
    case Settings::GraphicsAPI::Vulkan:
        window = std::make_unique<EmuWindow_Android_Vulkan>(s_surface, session_driver, false);
        secondary_window =
            std::make_unique<EmuWindow_Android_Vulkan>(s_secondary_surface, session_driver, true);
        break;
#elif !defined(ENABLE_OPENGL)
#error "At least one renderer must be enabled."
#endif
    }
    secondary_window->SetVisible(attached.shown && attached.secondary);

    Camera::RegisterFactory("image", std::make_unique<Camera::StillImage::Factory>());

    auto ndk_factory = std::make_unique<Camera::NDK::Factory>();
    g_ndk_factory = ndk_factory.get();
    Camera::RegisterFactory("ndk", std::move(ndk_factory));

    // Register frontend applets
    Frontend::RegisterDefaultApplets(system);
    system.RegisterMiiSelector(std::make_shared<MiiSelector::AndroidMiiSelector>());
    system.RegisterSoftwareKeyboard(std::make_shared<SoftwareKeyboard::AndroidKeyboard>());

    // Register microphone permission check
    system.RegisterMicPermissionCheck(&CheckMicPermission);

    // No PICA debugging on Android
    if (Settings::values.pica_debugging) {
        Pica::g_debug_context = Pica::DebugContext::Construct();
    } else {
        Pica::g_debug_context.reset();
    }

    InputManager::Init();

    window->MakeCurrent();

    // Check for cancellation before scanning custom textures.
    system.LeaveCustomTexturesToFrontend();

    if (!launches.Current(ticket)) {
        return Core::System::ResultStatus::Success;
    }
    system.RegisterAppLoaderEarly(app_loader);
    const auto elapsed_ms = [launch_start] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - launch_start).count();
    };
    LOG_INFO(Frontend, "[GP-Launch] loading core at {} ms", elapsed_ms());
    using Stage = Core::System::LoadStage;
    const auto progress = [&](Stage stage) {
        if (!launches.Current(ticket)) {
            throw LaunchCancelled{};
        }
        switch (stage) {
        case Stage::Cpu:
            LOG_INFO(Frontend, "[GP-Launch] starting CPU/cache at {} ms", elapsed_ms());
            break;
        case Stage::Services:
            LOG_INFO(Frontend, "[GP-Launch] starting services at {} ms", elapsed_ms());
            break;
        case Stage::Renderer:
            LOG_INFO(Frontend, "[GP-Launch] services ready at {} ms", elapsed_ms());
            RefreshLaunchSurfaces(ticket, false);
            LOG_INFO(Frontend, "[GP-Launch] creating renderer at {} ms", elapsed_ms());
            break;
        case Stage::Application:
            LOG_INFO(Frontend, "[GP-Launch] loading application at {} ms", elapsed_ms());
            break;
        }
    };
    const auto load_result = system.Load(*window, filepath, secondary_window.get(), progress);
    if (load_result != Core::System::ResultStatus::Success) {
        return load_result;
    }
    RefreshLaunchSurfaces(ticket, true);
    LOG_INFO(Frontend, "[GP-Launch] core ready at {} ms", elapsed_ms());

    using WindowPhase = Core::System::WindowPhase;
    system.RegisterOnInitCallback([ticket](WindowPhase phase) {
        if (phase == WindowPhase::Detach) {
            DetachWindows();
        } else {
            // Reused renderers skip BeforeRenderer, so their dirty handles are
            // consumed only at Ready, when notifications can reach the GPU.
            RefreshLaunchSurfaces(ticket, phase == WindowPhase::Ready);
        }
    });
    SCOPE_EXIT({ system.RegisterOnInitCallback({}); });

    if (!launches.Current(ticket)) {
        return Core::System::ResultStatus::Success;
    }
    system.FindCustomTextures();

    if (!launches.Activate(ticket)) {
        return Core::System::ResultStatus::Success;
    }
    // prepareLaunch reset the flag. Keep any pause requested while loading.

    LoadDiskCacheProgress(ticket, VideoCore::LoadCallbackStage::Prepare, 0, 0, "");

    system.GPU().ApplyPerProgramSettings(program_id);

    system.GPU().Renderer().Rasterizer()->LoadDefaultDiskResources(
        stop_run, [ticket](VideoCore::LoadCallbackStage stage, std::size_t progress,
                           std::size_t max, const std::string& object) {
            // The frontend sends the two boundary events itself, including on cache misses.
            if (stage != VideoCore::LoadCallbackStage::Prepare &&
                stage != VideoCore::LoadCallbackStage::Complete) {
                LoadDiskCacheProgress(ticket, stage, progress, max, object);
            }
        });
    if (!launches.Current(ticket)) {
        return Core::System::ResultStatus::Success;
    }
    // Activate also enables controller events. Reserve the startup load before
    // enabling state shortcuts, including quicksave targeting the same slot.
    if (startup_slot >= 0 &&
        !system.SendSignal(Core::System::Signal::Load, static_cast<u32>(startup_slot),
                           expected_state)) {
        LOG_ERROR(Frontend, "Cannot queue startup load for slot {}", startup_slot);
        return Core::System::ResultStatus::ErrorSavestate;
    }
    state_requests_ready = true;
    LoadDiskCacheProgress(ticket, VideoCore::LoadCallbackStage::Complete, 0, 0, "");

    if (opengl_windows) {
        present_thread = std::jthread(PresentLoop);
    }

    system.RegisterCoreLoopThreadId();
    SetPlayTimeRunning(program_id, true);
    SCOPE_EXIT({ SetPlayTimeRunning(program_id, false); });

    // Accepted saves may race Pause or Stop. Finish the existing request on the
    // emulation thread before sleeping or tearing down its guest.
    bool suspended = false;
    while (!stop_run || system.HasPendingSave()) {
        const bool paused = pause_emulation.load();
        if (paused && !suspended) {
            system.DSP().SetOutputPaused(true);
            if (auto handler = InputManager::NDKMotionHandler()) {
                handler->DisableSensors();
            }
            SetPlayTimeRunning(program_id, false);
            suspended = true;
        } else if (!paused && suspended && !stop_run) {
            window->PollEvents();
            if (auto handler = InputManager::NDKMotionHandler()) {
                handler->EnableSensors();
            }
            SetPlayTimeRunning(program_id, true);
            system.StartPerfInterval();
            system.DSP().SetOutputPaused(false);
            suspended = false;
        }
        if (paused && !system.HasPendingSave()) {
            std::unique_lock pause_lock{paused_mutex};
            running_cv.wait(pause_lock, [&system] {
                return !pause_emulation || stop_run || system.HasPendingSave();
            });
            continue;
        }

        // Apply service and renderer changes on the owning thread. Never
        // let a pending UI reload touch objects being replaced by Shutdown.
        if (!paused && settings_requested.load(std::memory_order_relaxed) && !stop_run &&
            settings_requested.exchange(false, std::memory_order_acquire)) {
            ApplyQueuedSettings(system);
        }
        const auto result = system.RunLoop(/*tight_loop=*/true, paused);
        // Preserve the failure even if Stop arrived during restore. Only UI delivery
        // is cancelled. An ordinary stop never creates a crash report.
        if (result == Core::System::ResultStatus::ErrorCoreExceptionRaised) [[unlikely]] {
            diagnostic = system.GetStatusDetails() == "SaveFix1:restore_failed" ? 1101 : 1102;
        }
        if (stop_run) {
            if (result == Core::System::ResultStatus::ErrorSavestate && system.SaveFailed()) {
                diagnostic = 1103; // Nonfatal notification, including after Activity teardown.
                return result;
            }
            if (result == Core::System::ResultStatus::Success && system.HasPendingSave()) {
                continue;
            }
            break;
        }
        if (GpuFault::Failed()) [[unlikely]] {
            LOG_ERROR(Frontend, "[Compat1] Ending graphics session title={:016X}", program_id);
            return Core::System::ResultStatus::ShutdownRequested;
        }
        if (result == Core::System::ResultStatus::Success) {
            continue;
        }
        if (result == Core::System::ResultStatus::ShutdownRequested) {
            return result; // This also exits the emulation activity
        } else {
            auto handler = InputManager::NDKMotionHandler();
            if (handler) {
                handler->DisableSensors();
            }
            if (!HandleCoreError(ticket, result, system.GetStatusDetails()) ||
                result == Core::System::ResultStatus::ErrorCoreExceptionRaised) {
                if (stop_run && result == Core::System::ResultStatus::ErrorSavestate &&
                    system.SaveFailed()) {
                    diagnostic = 1103;
                    return result;
                }
                // Frontend requests us to abort, return a shutdown request.
                return Core::System::ResultStatus::ShutdownRequested;
            }
            handler = InputManager::NDKMotionHandler();
            if (handler && !paused) {
                handler->EnableSensors();
            }
        }
    }

    return Core::System::ResultStatus::Success;
}

/// Opens the Vulkan library, with the given driver in place of the system's if there is one.
/// With probe_custom_driver that driver is made to prove that it works before it is taken.
/// JNI result codes match DriverTrial in the Android frontend.
enum class DriverLoad : jint { Unavailable = 0, System = 1, Requested = 2 };

DriverLoad InitializeGpuDriver(const std::string& hook_lib_dir, const std::string& custom_driver_dir,
                               const std::string& custom_driver_name,
                               const std::string& file_redirect_dir, bool probe_custom_driver,
                               bool require_turnip) {
    Common::GpuDriverStatus::Set({});
    bool custom_driver_taken{};
#if defined(ENABLE_VULKAN) && CITRA_ARCH(arm64)
    void* handle{};
    const char* file_redirect_dir_{};
    int featureFlags{};

#ifdef CITRA_ENABLE_TRACE_MARKERS
    // Before the driver is loaded, which reads its environment as it comes in: what the last
    // run left is put with the logs (the driver starts its log anew), then the settings of
    // diag.txt are taken and the driver is told where to write
    Common::Diagnostics::LoadControlFile();
    Common::Diagnostics::CollectFiles();
    Common::Diagnostics::PrepareDriverEnvironment();
    Common::TraceMarkers::RefreshSettings();
    Common::Diagnostics::LogDeviceReport();
#endif

    // Enable driver file redirection when renderer debugging is enabled.
    if (Settings::values.renderer_debug && file_redirect_dir.size()) {
        featureFlags |= ADRENOTOOLS_DRIVER_FILE_REDIRECT;
        file_redirect_dir_ = file_redirect_dir.c_str();
    }

    // Try to load a custom driver.
    if (custom_driver_name.size()) {
        handle = adrenotools_open_libvulkan(
            RTLD_NOW, featureFlags | ADRENOTOOLS_DRIVER_CUSTOM, nullptr, hook_lib_dir.c_str(),
            custom_driver_dir.c_str(), custom_driver_name.c_str(), file_redirect_dir_, nullptr);
        if (handle && probe_custom_driver) {
            const auto start = std::chrono::steady_clock::now();
            std::string description;
            const bool works = ProbeVulkanDriver(handle, require_turnip, description);
            LOG_INFO(
                Frontend, "GPU driver {} {}: {} ({:.1f} ms)", custom_driver_name,
                works ? "works" : "is not used", description,
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                    .count());
            if (!works) {
                dlclose(handle);
                handle = nullptr;
            }
        }
        custom_driver_taken = handle != nullptr;
    }

    // Try to load the system driver.
    if (!handle) {
        handle = adrenotools_open_libvulkan(RTLD_NOW, featureFlags, nullptr, hook_lib_dir.c_str(),
                                            nullptr, nullptr, file_redirect_dir_, nullptr);
    }

    // Some Android environments expose the platform loader but cannot create the
    // namespace used by adrenotools. Keep successful driver selections untouched.
    if (!handle) {
        handle = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
        if (!handle) {
            const char* error = dlerror();
            LOG_ERROR(Frontend, "System Vulkan fallback failed: {}", error ? error : "unknown");
        } else if (!dlsym(handle, "vkGetInstanceProcAddr")) {
            LOG_ERROR(Frontend, "System Vulkan fallback missing vkGetInstanceProcAddr");
            dlclose(handle);
            handle = nullptr;
        } else {
            LOG_INFO(Frontend, "Loaded system Vulkan fallback via dlopen");
        }
    }
    auto next = std::make_shared<Common::DynamicLibrary>(handle);
#endif
    std::scoped_lock lock{vulkan_library_mutex};
#if defined(ENABLE_VULKAN) && CITRA_ARCH(arm64)
    vulkan_library.swap(next);
#endif
    if (!vulkan_library || !vulkan_library->IsLoaded()) {
        return DriverLoad::Unavailable;
    }
    return custom_driver_taken ? DriverLoad::Requested : DriverLoad::System;
}

void Frontend::Bezel::Publish(bool secondary, const Windows& windows) {
    // Only send changed geometry. The UI retains the last snapshot for a newly attached view.
    static std::array<Windows, 2> last{};
    static std::mutex publish_mutex;
    std::scoped_lock lock{publish_mutex};
    if (last[secondary] == windows) {
        return;
    }
    auto* env = IDCache::GetEnvForThread();
    const auto cls = IDCache::GetNativeLibraryClass();
    static const auto method = env->GetStaticMethodID(cls, "onBezelWindows", "(Z[I)V");
    const auto coords = env->NewIntArray(windows.size());
    if (coords && method) {
        env->SetIntArrayRegion(coords, 0, windows.size(), windows.data());
        env->CallStaticVoidMethod(cls, method, static_cast<jboolean>(secondary), coords);
        if (!env->ExceptionCheck()) {
            last[secondary] = windows;
        }
    }
    if (coords) {
        env->DeleteLocalRef(coords);
    }
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        LOG_WARNING(Frontend, "Could not notify bezel geometry");
    }
}

extern "C" {

JNIEXPORT void JNICALL Java_org_citra_citra_1emu_NativeLibrary_setBezelLayout(
    JNIEnv* env, jobject, jboolean portrait, jintArray input) {
    Frontend::Bezel::Geometry geometry{};
    if (input && env->GetArrayLength(input) == static_cast<jsize>(geometry.size()))
        env->GetIntArrayRegion(input, 0, geometry.size(), geometry.data());
    Frontend::Bezel::Set(portrait, geometry);
}

jboolean Java_org_citra_citra_1emu_NativeLibrary_validateSharedFont(JNIEnv* env, jobject,
                                                                    jbyteArray bytes) {
    return !PrepareFont(env, bytes).empty();
}

static void ReplaceSurface(JNIEnv* env, jobject surface, bool secondary) {
    Surfaces::Handle next;
    if (surface) {
        auto* native = ANativeWindow_fromSurface(env, surface);
        if (!native) {
            LOG_WARNING(Frontend, "Could not acquire Android surface (secondary={})", secondary);
        } else {
            next.reset(native, ANativeWindow_release);
        }
    }
    std::scoped_lock lock{surface_mutex};
    surfaces.Replace(secondary, std::move(next));
    surface_cv.notify_all();
    PublishWindowChanges();
}

void Java_org_citra_citra_1emu_NativeLibrary_surfaceChanged(JNIEnv* env, jobject, jobject surf) {
    ReplaceSurface(env, surf, false);
}

void Java_org_citra_citra_1emu_NativeLibrary_secondarySurfaceChanged(JNIEnv* env, jobject,
                                                                     jobject surf) {
    ReplaceSurface(env, surf, true);
}

void Java_org_citra_citra_1emu_NativeLibrary_secondaryDisplayShown(JNIEnv*, jobject, jboolean shown) {
    std::scoped_lock lock{surface_mutex};
    if (surfaces.Show(shown)) {
        PublishWindowChanges();
    }
}

void Java_org_citra_citra_1emu_NativeLibrary_secondarySurfaceDestroyed(JNIEnv* env, jobject) {
    ReplaceSurface(env, nullptr, true);
}

void Java_org_citra_citra_1emu_NativeLibrary_surfaceDestroyed(JNIEnv* env, jobject) {
    ReplaceSurface(env, nullptr, false);
}

jint JNICALL Java_org_citra_citra_1emu_NativeLibrary_initializeGpuDriver(
    JNIEnv* env, jobject obj, jstring hook_lib_dir, jstring custom_driver_dir,
    jstring custom_driver_name, jstring file_redirect_dir, jboolean probe_custom_driver,
    jboolean require_turnip) {
    return static_cast<jint>(InitializeGpuDriver(
        GetJString(env, hook_lib_dir), GetJString(env, custom_driver_dir),
        GetJString(env, custom_driver_name), GetJString(env, file_redirect_dir),
        probe_custom_driver, require_turnip));
}

jstring JNICALL Java_org_citra_citra_1emu_NativeLibrary_lastVulkanDevice(JNIEnv* env, jobject) {
    return ToJString(env, Common::GpuDriverStatus::Get());
}

void Java_org_citra_citra_1emu_NativeLibrary_notifyOrientationChange([[maybe_unused]] JNIEnv* env,
                                                                     [[maybe_unused]] jobject obj,
                                                                     jint layout_option,
                                                                     jint rotation,
                                                                     jboolean portrait) {
    Settings::values.layout_option = static_cast<Settings::LayoutOption>(layout_option);
}
void Java_org_citra_citra_1emu_NativeLibrary_updateFramebuffer([[maybe_unused]] JNIEnv* env,
                                                               [[maybe_unused]] jobject obj,
                                                               jboolean is_portrait_mode) {
    std::scoped_lock lock{surface_mutex};
    pending_portrait = is_portrait_mode;
    PublishWindowChanges();
}

void Java_org_citra_citra_1emu_NativeLibrary_swapScreens([[maybe_unused]] JNIEnv* env,
                                                         [[maybe_unused]] jobject obj,
                                                         jboolean swap_screens, jint rotation) {
    std::scoped_lock lock{surface_mutex};
    Settings::values.swap_screen = swap_screens;
    pending_portrait = AndroidUtils::IsPortraitMode();
    PublishWindowChanges();
    InputManager::screen_rotation = rotation;
    Camera::NDK::g_rotation = rotation;
}

jint Java_org_citra_citra_1emu_NativeLibrary_getScreenFilterStatus(JNIEnv*, jobject) {
    return static_cast<jint>(
        VideoCore::RendererBase::screen_filter_status.load(std::memory_order_relaxed));
}

void Java_org_citra_citra_1emu_NativeLibrary_setDisplayRefreshInfo([[maybe_unused]] JNIEnv* env,
                                                                   [[maybe_unused]] jobject obj,
                                                                   jfloat active_hz,
                                                                   jfloat max_supported_hz) {
#ifdef ENABLE_VULKAN
    Vulkan::SetDisplayRefreshRates(active_hz, max_supported_hz, false);
#endif
}

void Java_org_citra_citra_1emu_NativeLibrary_setSecondaryDisplayRefreshInfo(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jobject obj, jfloat active_hz,
    jfloat max_supported_hz) {
#ifdef ENABLE_VULKAN
    Vulkan::SetDisplayRefreshRates(active_hz, max_supported_hz, true);
#endif
}

void Java_org_citra_citra_1emu_NativeLibrary_setScreenUpscaling([[maybe_unused]] JNIEnv* env,
                                                                [[maybe_unused]] jobject obj,
                                                                jint upscaling, jint sharpness,
                                                                jboolean bottom, jint output,
                                                                jboolean supersampling,
                                                                jint resolution_quarters) {
    {
        std::scoped_lock queue{config_queue_mutex};
        queued_preview = UpscalingPreview{
            Core::running_title_id.load(), static_cast<Settings::ScreenUpscaling>(upscaling),
            static_cast<u32>(sharpness), bottom != JNI_FALSE, static_cast<u32>(output),
            supersampling != JNI_FALSE, resolution_quarters};
        settings_requested.store(true, std::memory_order_release);
    }
    LOG_INFO(Frontend,
             "Screen upscaling set to {} at {}%{}, output resolution to {}%, supersampling {}",
             upscaling, sharpness, bottom != JNI_FALSE ? ", the bottom screen too" : "", output,
             supersampling != JNI_FALSE ? "on" : "off");
}

jint Java_org_citra_citra_1emu_NativeLibrary_getActiveLatencyMode(JNIEnv*, jobject) {
    std::scoped_lock lock{AndroidSession::config_mutex};
    return static_cast<jint>(Settings::values.latency_mode.GetValue());
}

void Java_org_citra_citra_1emu_NativeLibrary_setLatencySettings([[maybe_unused]] JNIEnv* env,
                                                                [[maybe_unused]] jobject obj,
                                                                jint latency_mode,
                                                                jint run_ahead_frames) {
    const jint clamped_latency = std::clamp(
        latency_mode, static_cast<jint>(Settings::LatencyMode::Standard),
        static_cast<jint>(Settings::LatencyMode::DirectFrontBuffer));
    const int clamped_run_ahead = std::clamp(
        static_cast<int>(run_ahead_frames), 0,
        static_cast<int>(Core::RunAheadPolicy::Thresholds::MAX_RUN_AHEAD_FRAMES));
    {
        std::scoped_lock queue{config_queue_mutex};
        queued_latency = LatencyPreview{Core::running_title_id.load(),
                                        static_cast<Settings::LatencyMode>(clamped_latency),
                                        clamped_run_ahead};
        settings_requested.store(true, std::memory_order_release);
    }
    LOG_INFO(Frontend, "Latency preview requested mode={}, run-ahead frames={}", clamped_latency,
             clamped_run_ahead);
}

jboolean Java_org_citra_citra_1emu_NativeLibrary_areKeysAvailable([[maybe_unused]] JNIEnv* env,
                                                                  [[maybe_unused]] jobject obj) {
    HW::AES::InitKeys();
    return HW::AES::IsKeyXAvailable(HW::AES::KeySlotID::NCCHSecure1) &&
           HW::AES::IsKeyXAvailable(HW::AES::KeySlotID::NCCHSecure2);
}

jstring Java_org_citra_citra_1emu_NativeLibrary_getHomeMenuPath(JNIEnv* env,
                                                                [[maybe_unused]] jobject obj,
                                                                jint region) {
    const std::string path = Core::GetHomeMenuNcchPath(region);
    if (FileUtil::Exists(path)) {
        return ToJString(env, path);
    }
    return ToJString(env, "");
}

jint Java_org_citra_citra_1emu_NativeLibrary_compressFileNative(JNIEnv* env, jobject obj,
                                                                jstring j_input_path,
                                                                jstring j_output_path) {
    const std::string input_path = GetJString(env, j_input_path);
    const std::string output_path = GetJString(env, j_output_path);

    if (Service::FS::IsInstalledApplication(input_path)) {
        return static_cast<jint>(CompressionStatus::Installed_Application);
    }

    auto loader_info = Loader::GetLoaderFileInfo(input_path);
    if (!loader_info.is_valid || !loader_info.is_compress_supported) {
        LOG_ERROR(
            Frontend,
            "Error compressing file {}, the selected file is not a compatible 3DS ROM format or is "
            "encrypted.",
            input_path);
        return static_cast<jint>(CompressionStatus::Compress_Unsupported);
    }
    if (loader_info.is_compressed) {
        LOG_ERROR(Frontend, "Error compressing file {}, the selected file is already compressed",
                  input_path);
        return static_cast<jint>(CompressionStatus::Compress_AlreadyCompressed);
    }

    auto progress = [](std::size_t processed, std::size_t total) {
        JNIEnv* env = IDCache::GetEnvForThread();
        env->CallStaticVoidMethod(IDCache::GetNativeLibraryClass(),
                                  IDCache::GetCompressProgressMethod(), static_cast<jlong>(total),
                                  static_cast<jlong>(processed));
    };

    bool success = FileUtil::CompressZ3DSFile(input_path, output_path, loader_info.underlying_magic,
                                              loader_info.default_compress_frame_size, progress,
                                              loader_info.default_metadata);
    if (!success) {
        FileUtil::Delete(output_path);
        return static_cast<jint>(CompressionStatus::Compress_Failed);
    }

    return static_cast<jint>(CompressionStatus::Success);
}

jint Java_org_citra_citra_1emu_NativeLibrary_decompressFileNative(JNIEnv* env, jobject obj,
                                                                  jstring j_input_path,
                                                                  jstring j_output_path) {
    const std::string input_path = GetJString(env, j_input_path);
    const std::string output_path = GetJString(env, j_output_path);

    if (Service::FS::IsInstalledApplication(input_path)) {
        return static_cast<jint>(CompressionStatus::Installed_Application);
    }

    auto loader_info = Loader::GetLoaderFileInfo(input_path);
    if (!loader_info.is_valid || !loader_info.is_compress_supported) {
        LOG_ERROR(Frontend,
                  "Error decompressing file {}, the selected file is not a compatible 3DS ROM "
                  "format or is "
                  "encrypted.",
                  input_path);
        return static_cast<jint>(CompressionStatus::Decompress_Unsupported);
    }
    if (!loader_info.is_compressed) {
        LOG_ERROR(Frontend,
                  "Error decompressing file {}, the selected file is already decompressed",
                  input_path);
        return static_cast<jint>(CompressionStatus::Decompress_NotCompressed);
    }

    auto progress = [](std::size_t processed, std::size_t total) {
        JNIEnv* env = IDCache::GetEnvForThread();
        env->CallStaticVoidMethod(IDCache::GetNativeLibraryClass(),
                                  IDCache::GetCompressProgressMethod(), static_cast<jlong>(total),
                                  static_cast<jlong>(processed));
    };

    bool success = FileUtil::DeCompressZ3DSFile(input_path, output_path, progress);
    if (!success) {
        FileUtil::Delete(output_path);
        return static_cast<jint>(CompressionStatus::Decompress_Failed);
    }

    return static_cast<jint>(CompressionStatus::Success);
}

jstring Java_org_citra_citra_1emu_NativeLibrary_getRecommendedExtension(
    JNIEnv* env, jobject obj, jstring j_input_path, jboolean j_should_compress) {
    const std::string input_path = GetJString(env, j_input_path);

    const auto info = Loader::GetLoaderFileInfo(input_path);
    if (!info.is_valid || !info.is_compress_supported) {
        return env->NewStringUTF("");
    }
    return env->NewStringUTF(j_should_compress ? info.recommended_compressed_extension.c_str()
                                               : info.recommended_plain_extension.c_str());
}

void Java_org_citra_citra_1emu_NativeLibrary_setUserDirectory(JNIEnv* env,
                                                              [[maybe_unused]] jobject obj,
                                                              jstring j_directory) {
    FileUtil::SetCurrentDir(GetJString(env, j_directory));
}

jobjectArray Java_org_citra_citra_1emu_NativeLibrary_getInstalledGamePathsImpl(
    JNIEnv* env, [[maybe_unused]] jclass clazz) {
    std::scoped_lock scan_lock{publication_gate};
    if (cia_recovery_needed && !pending_title)
        return env->NewObjectArray(0, env->FindClass("java/lang/String"), nullptr);
    std::vector<std::string> games;
    Service::FS::MediaType media_type;
    const FileUtil::DirectoryEntryCallable ScanDir = [&games, &ScanDir, &media_type](
                                                         u64*, const std::string& directory,
                                                         const std::string& virtual_name) {
        if (virtual_name.ends_with(".rfpart") || virtual_name.ends_with(".rfbackup"))
            return true;
        std::string path = directory + virtual_name;
        if (FileUtil::IsDirectory(path)) {
            // Save data directories under title/<high>/<low>/data never contain installed titles.
            if (virtual_name == "data") {
                return true;
            }
            path += '/';
            FileUtil::ForeachDirectoryEntry(nullptr, path, ScanDir);
        } else {
            // GetLoader also recognizes archived programs by their contents. Only
            // published title content can be listed and uninstalled by title ID.
            if (virtual_name.size() < 4 ||
                Common::ToLower(virtual_name.substr(virtual_name.size() - 4)) != ".app") {
                return true;
            }
            if (!FileUtil::Exists(path))
                return false;
            auto loader = Loader::GetLoader(path);
            if (loader) {
                if (pending_title) {
                    u64 id{};
                    if (loader->ReadProgramId(id) != Loader::ResultStatus::Success ||
                        !Service::AM::InstallTransaction::UnrelatedGame(pending_title, id))
                        return true;
                }
                bool executable{};
                const Loader::ResultStatus result = loader->IsExecutable(executable);
                if (Loader::ResultStatus::Success == result && executable) {
                    games.emplace_back(path + "|" + std::to_string(static_cast<int>(media_type)));
                }
            }
        }
        return true;
    };
    media_type = Service::FS::MediaType::SDMC;
    ScanDir(nullptr, "",
            FileUtil::GetUserPath(FileUtil::UserPath::SDMCDir) +
                "Nintendo "
                "3DS/00000000000000000000000000000000/"
                "00000000000000000000000000000000/title/00040000");
    media_type = Service::FS::MediaType::NAND;
    ScanDir(nullptr, "",
            FileUtil::GetUserPath(FileUtil::UserPath::NANDDir) +
                "00000000000000000000000000000000/title/00040010");
    jobjectArray jgames = env->NewObjectArray(static_cast<jsize>(games.size()),
                                              env->FindClass("java/lang/String"), nullptr);
    for (jsize i = 0; i < games.size(); ++i)
        env->SetObjectArrayElement(jgames, i, env->NewStringUTF(games[i].c_str()));
    return jgames;
}

jlongArray Java_org_citra_citra_1emu_NativeLibrary_getSystemTitleIds(JNIEnv* env,
                                                                     [[maybe_unused]] jobject obj,
                                                                     jint system_type,
                                                                     jint region) {
    const auto mode = static_cast<Core::SystemTitleSet>(system_type);
    const std::vector<u64> titles = Core::GetSystemTitleIds(mode, region);
    jlongArray jTitles = env->NewLongArray(titles.size());
    env->SetLongArrayRegion(jTitles, 0, titles.size(),
                            reinterpret_cast<const jlong*>(titles.data()));
    return jTitles;
}

jbooleanArray Java_org_citra_citra_1emu_NativeLibrary_areSystemTitlesInstalled(
    JNIEnv* env, [[maybe_unused]] jobject obj) {
    const auto installed = Core::AreSystemTitlesInstalled();
    jbooleanArray jInstalled = env->NewBooleanArray(2);
    jboolean* elements = env->GetBooleanArrayElements(jInstalled, nullptr);

    elements[0] = installed.first ? JNI_TRUE : JNI_FALSE;
    elements[1] = installed.second ? JNI_TRUE : JNI_FALSE;

    env->ReleaseBooleanArrayElements(jInstalled, elements, 0);

    return jInstalled;
}

void Java_org_citra_citra_1emu_NativeLibrary_uninstallSystemFiles(JNIEnv* env,
                                                                  [[maybe_unused]] jobject obj,
                                                                  jboolean old3ds) {
    Core::UninstallSystemFiles(old3ds ? Core::SystemTitleSet::Old3ds
                                      : Core::SystemTitleSet::New3ds);
}

jobject Java_org_citra_citra_1emu_NativeLibrary_downloadTitleFromNus([[maybe_unused]] JNIEnv* env,
                                                                     [[maybe_unused]] jobject obj,
                                                                     jlong title) {
    [[maybe_unused]] const auto title_id = static_cast<u64>(title);
    Service::AM::InstallStatus status = Service::AM::InstallFromNus(title_id);
    if (status != Service::AM::InstallStatus::Success) {
        return IDCache::GetJavaCiaInstallStatus(status);
    }
    return IDCache::GetJavaCiaInstallStatus(Service::AM::InstallStatus::Success);
}

[[maybe_unused]] static bool CheckKgslPresent() {
    constexpr auto KgslPath{"/dev/kgsl-3d0"};

    return access(KgslPath, F_OK) == 0;
}

[[maybe_unused]] bool SupportsCustomDriver() {
    return android_get_device_api_level() >= 28;
}

jboolean JNICALL Java_org_citra_citra_1emu_utils_GpuDriverHelper_supportsCustomDriverLoading(
    JNIEnv* env, jobject instance) {
#ifdef CITRA_ARCH_arm64
    return SupportsCustomDriver();
#else
    return false;
#endif
}

jboolean JNICALL Java_org_citra_citra_1emu_utils_GpuDriverHelper_isAdrenoGpu(JNIEnv* env,
                                                                             jobject instance) {
    return CheckKgslPresent();
}

// TODO(xperia64): ensure these cannot be called in an invalid state (e.g. after StopEmulation)
void Java_org_citra_citra_1emu_NativeLibrary_unPauseEmulation([[maybe_unused]] JNIEnv* env,
                                                              [[maybe_unused]] jobject obj) {
    {
        std::lock_guard lock(paused_mutex);
        pause_emulation = false;
    }
    Common::Hitches::NotePaused(false);
    running_cv.notify_all();
}

void Java_org_citra_citra_1emu_NativeLibrary_pauseEmulation([[maybe_unused]] JNIEnv* env,
                                                            [[maybe_unused]] jobject obj) {
    {
        std::lock_guard lock(paused_mutex);
        pause_emulation = true;
    }
    Common::Hitches::NotePaused(true);
}

void Java_org_citra_citra_1emu_NativeLibrary_stopEmulation(JNIEnv*, jobject, jlong launch) {
    std::lock_guard lock(paused_mutex);
    if (launches.Cancel(static_cast<LaunchControl::Ticket>(launch))) {
        WakeStoppedLaunch();
    }
}

jlong Java_org_citra_citra_1emu_NativeLibrary_prepareLaunch(JNIEnv*, jobject) {
    std::lock_guard lock(paused_mutex);
    const auto ticket = launches.Interrupt();
    WakeStoppedLaunch();
    return static_cast<jlong>(ticket);
}

jboolean Java_org_citra_citra_1emu_NativeLibrary_isRunning([[maybe_unused]] JNIEnv* env,
                                                           [[maybe_unused]] jobject obj) {
    return static_cast<jboolean>(!stop_run);
}

jlong Java_org_citra_citra_1emu_NativeLibrary_getRunningTitleId([[maybe_unused]] JNIEnv* env,
                                                                [[maybe_unused]] jobject obj) {
    return static_cast<jlong>(Core::running_title_id.load());
}

jboolean Java_org_citra_citra_1emu_NativeLibrary_onGamePadEvent([[maybe_unused]] JNIEnv* env,
                                                                [[maybe_unused]] jobject obj,
                                                                [[maybe_unused]] jstring j_device,
                                                                jint j_button, jint action) {
    const auto handler = InputManager::ButtonHandler();
    if (!handler || stop_run) {
        return JNI_FALSE;
    }
    return static_cast<jboolean>(action ? handler->PressKey(j_button) : handler->ReleaseKey(j_button));
}

jboolean Java_org_citra_citra_1emu_NativeLibrary_onGamePadMoveEvent(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jobject obj, [[maybe_unused]] jstring j_device,
    jint axis, jfloat x, jfloat y) {
    // Clamp joystick movement to supported minimum and maximum
    // Citra uses an inverted y axis sent by the frontend
    x = std::clamp(x, -1.f, 1.f);
    y = std::clamp(-y, -1.f, 1.f);

    // Clamp the input to a circle (while touch input is already clamped in the frontend, gamepad is
    // unknown)
    float r = x * x + y * y;
    if (r > 1.0f) {
        r = std::sqrt(r);
        x /= r;
        y /= r;
    }
    const auto handler = InputManager::AnalogHandler();
    return static_cast<jboolean>(handler && !stop_run && handler->MoveJoystick(axis, x, y));
}

jboolean Java_org_citra_citra_1emu_NativeLibrary_onGamePadAxisEvent(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jobject obj, [[maybe_unused]] jstring j_device,
    jint axis_id, jfloat axis_val) {
    const auto handler = InputManager::ButtonHandler();
    return static_cast<jboolean>(handler && !stop_run && handler->AnalogButtonEvent(axis_id, axis_val));
}

jboolean Java_org_citra_citra_1emu_NativeLibrary_onTouchEvent([[maybe_unused]] JNIEnv* env,
                                                              [[maybe_unused]] jobject obj,
                                                              jfloat x, jfloat y,
                                                              jboolean pressed) {
    std::scoped_lock lock{touch_mutex};
    if (surfaces.detached || !window) {
        return JNI_FALSE;
    }
    return static_cast<jboolean>(
        window->OnTouchEvent(static_cast<int>(x + 0.5), static_cast<int>(y + 0.5), pressed));
}

void Java_org_citra_citra_1emu_NativeLibrary_onTouchMoved([[maybe_unused]] JNIEnv* env,
                                                          [[maybe_unused]] jobject obj, jfloat x,
                                                          jfloat y) {
    std::scoped_lock lock{touch_mutex};
    if (surfaces.detached || !window) {
        return;
    }
    window->OnTouchMoved((int)x, (int)y);
}

jboolean Java_org_citra_citra_1emu_NativeLibrary_onSecondaryTouchEvent([[maybe_unused]] JNIEnv* env,
                                                                       [[maybe_unused]] jobject obj,
                                                                       jfloat x, jfloat y,
                                                                       jboolean pressed) {
    std::scoped_lock lock{touch_mutex};
    if (surfaces.detached || !secondary_window) {
        return JNI_FALSE;
    }
    return static_cast<jboolean>(secondary_window->OnTouchEvent(
        static_cast<int>(x + 0.5), static_cast<int>(y + 0.5), pressed));
}

void Java_org_citra_citra_1emu_NativeLibrary_onSecondaryTouchMoved([[maybe_unused]] JNIEnv* env,
                                                                   [[maybe_unused]] jobject obj,
                                                                   jfloat x, jfloat y) {
    std::scoped_lock lock{touch_mutex};
    if (!surfaces.detached && secondary_window) {
        secondary_window->OnTouchMoved((int)x, (int)y);
    }
}

jlong Java_org_citra_citra_1emu_NativeLibrary_getTitleId(JNIEnv* env, [[maybe_unused]] jobject obj,
                                                         jstring j_filename) {
    std::string filepath = GetJString(env, j_filename);
    const auto loader = Loader::GetLoader(filepath);

    u64 title_id{};
    if (loader) {
        loader->ReadProgramId(title_id);
    }
    return static_cast<jlong>(title_id);
}

jboolean Java_org_citra_citra_1emu_NativeLibrary_getIsSystemTitle(JNIEnv* env,
                                                                  [[maybe_unused]] jobject obj,
                                                                  jstring path) {
    const std::string filepath = GetJString(env, path);
    const auto loader = Loader::GetLoader(filepath);

    // Since we also read through invalid file extensions, we have to check if the loader is valid
    if (loader == nullptr) {
        return false;
    }

    u64 program_id = 0;
    loader->ReadProgramId(program_id);
    return ((program_id >> 32) & 0xFFFFFFFF) == 0x00040010;
}

void Java_org_citra_citra_1emu_NativeLibrary_createConfigFile([[maybe_unused]] JNIEnv* env,
                                                              [[maybe_unused]] jobject obj) {
    Config{};
}

void Java_org_citra_citra_1emu_NativeLibrary_initUserStorage(JNIEnv* env, jobject, jstring filename,
                                                             jstring profile) {
    AppStorage::profile = GetJString(env, profile);
    Common::Log::Initialize(GetJString(env, filename));
    Common::Log::Start();
    LOG_INFO(Frontend, "Logging backend initialised");
}

void Java_org_citra_citra_1emu_NativeLibrary_logUserDirectory(JNIEnv* env,
                                                              [[maybe_unused]] jobject obj,
                                                              jstring j_path) {
    std::string_view path = env->GetStringUTFChars(j_path, 0);
    LOG_INFO(Frontend, "User directory path: {}", path);
    env->ReleaseStringUTFChars(j_path, path.data());
}

void Java_org_citra_citra_1emu_NativeLibrary_reloadSettings([[maybe_unused]] JNIEnv* env,
                                                            [[maybe_unused]] jobject obj) {
    AndroidSession::ReloadSettings();
}

jdoubleArray Java_org_citra_citra_1emu_NativeLibrary_getPerfStats(JNIEnv* env,
                                                                  [[maybe_unused]] jobject obj) {
    auto& core = Core::System::GetInstance();
    jdoubleArray j_stats = env->NewDoubleArray(10);

    if (core.IsPoweredOn()) {
        auto results = core.GetAndResetPerfStats();

        // Converting the structure into an array makes it easier to pass it to the frontend
        double stats[10] = {results.system_fps,
                            results.game_fps,
                            results.emulation_speed,
                            results.time_vblank_interval,
                            results.time_hle_svc,
                            results.time_hle_ipc,
                            results.time_gpu,
                            results.time_swap,
                            results.time_remaining,
                            static_cast<double>(results.run_ahead_depth)};

        env->SetDoubleArrayRegion(j_stats, 0, 10, stats);
    }

    return j_stats;
}

void Java_org_citra_citra_1emu_NativeLibrary_setHitchOverlayEnabled([[maybe_unused]] JNIEnv* env,
                                                                    [[maybe_unused]] jobject obj,
                                                                    jboolean enabled) {
    Common::Hitches::SetOverlayEnabled(enabled);
}

jstring Java_org_citra_citra_1emu_NativeLibrary_getHitchOverlayText(JNIEnv* env,
                                                                    [[maybe_unused]] jobject obj) {
    return ToJString(env, Common::Hitches::OverlayText());
}

jobjectArray Java_org_citra_citra_1emu_NativeLibrary_getPostProcessingShaders(
    JNIEnv* env, [[maybe_unused]] jobject obj) {
    return ToJStringArray(env, VideoCore::GetPostProcessingShaderList(false));
}

void Java_org_citra_citra_1emu_NativeLibrary_setShaderPresetFolder(JNIEnv* env,
                                                                   [[maybe_unused]] jobject obj,
                                                                   jstring j_folder) {
    VideoCore::SetShaderPresetFolder(GetJString(env, j_folder));
}

jboolean Java_org_citra_citra_1emu_NativeLibrary_isShaderPresetSupported(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jobject obj) {
    // librashader, which runs them, is in the app only where it was built with it
    static const bool supported = dlopen("librashader.so", RTLD_LAZY) != nullptr;
    return supported;
}

jint Java_org_citra_citra_1emu_NativeLibrary_run(JNIEnv* env, jobject, jstring j_path, jlong launch,
                                                 jint startup_slot, jlong expected_state,
                                                 jobjectArray j_content) {
    const auto ticket = static_cast<LaunchControl::Ticket>(launch);
    // A launch request interrupts staging at the next checkpoint. A publication
    // already in progress finishes or rolls back before the loader opens a title.
    ++game_requests;
    std::unique_lock title_lock{title_gate};
    --game_requests;
    if (!launches.Current(ticket)) {
        return 0;
    }
    jint diagnostic = 0;
    auto result = Core::System::ResultStatus::ErrorLoader;
    GpuFault::reason.store(GpuFault::Reason::None);
    GpuFault::Guard("game launch or execution", [&] {
        const std::string path = GetJString(env, j_path);
        {
            std::scoped_lock publish{publication_gate};
            RecoverTitles();
        }
        if (!cia_recovery_needed || pending_title != 0) {
            try {
                std::vector<std::string> paths;
                const jsize count = env->GetArrayLength(j_content);
                for (jsize i = 0; i < count; ++i) {
                    const auto path_item = static_cast<jstring>(env->GetObjectArrayElement(j_content, i));
                    paths.push_back(GetJString(env, path_item));
                    env->DeleteLocalRef(path_item);
                }
                result = RunCitra(path, ticket, startup_slot, static_cast<u64>(expected_state),
                                  diagnostic, std::move(paths));
            } catch (const LaunchCancelled&) {
                result = Core::System::ResultStatus::Success;
            }
        }
    });
    const auto fault = GpuFault::reason.load();
    title_lock.unlock();
    // Drain the game session on the emulation thread, including normal exits.
    Common::Log::Flush();
    if (fault != GpuFault::Reason::None || diagnostic) {
        return fault != GpuFault::Reason::None ? static_cast<jint>(fault) : diagnostic;
    }
#ifdef CITRA_ENABLE_TRACE_MARKERS
    // The driver's log and what else was written for this game, to where the user finds it
    Common::Diagnostics::CollectFiles();
#endif
    return static_cast<jint>(result);
}

void Java_org_citra_citra_1emu_NativeLibrary_reloadCameraDevices([[maybe_unused]] JNIEnv* env,
                                                                 [[maybe_unused]] jobject obj) {
    if (g_ndk_factory) {
        g_ndk_factory->ReloadCameraDevices();
    }
}

jboolean Java_org_citra_citra_1emu_NativeLibrary_loadAmiibo(JNIEnv* env,
                                                            [[maybe_unused]] jobject obj,
                                                            jstring j_file) {
    std::string filepath = GetJString(env, j_file);
    Core::System& system{Core::System::GetInstance()};
    Service::SM::ServiceManager& sm = system.ServiceManager();
    auto nfc = sm.GetService<Service::NFC::Module::Interface>("nfc:u");
    if (nfc == nullptr) {
        return static_cast<jboolean>(false);
    }

    return static_cast<jboolean>(nfc->LoadAmiibo(filepath));
}

void Java_org_citra_citra_1emu_NativeLibrary_removeAmiibo([[maybe_unused]] JNIEnv* env,
                                                          [[maybe_unused]] jobject obj) {
    Core::System& system{Core::System::GetInstance()};
    Service::SM::ServiceManager& sm = system.ServiceManager();
    auto nfc = sm.GetService<Service::NFC::Module::Interface>("nfc:u");
    if (nfc == nullptr) {
        return;
    }

    nfc->RemoveAmiibo();
}

// init multiplayer class
JNIEXPORT void JNICALL
Java_org_citra_citra_1emu_NativeLibrary_initMultiplayer(JNIEnv* env, [[maybe_unused]] jobject obj) {
    if (multiplayer) {
        return;
    }

    announce_multiplayer_session = std::make_shared<Network::AnnounceMultiplayerSession>(
        Service::CFG::GetUsername(Core::System::GetInstance()));

    multiplayer = std::make_unique<AndroidMultiplayer>(Core::System::GetInstance(),
                                                       announce_multiplayer_session);
    multiplayer->NetworkInit();
}

JNIEXPORT jobjectArray JNICALL Java_org_citra_citra_1emu_utils_NetPlayManager_netPlayGetPublicRooms(
    JNIEnv* env, [[maybe_unused]] jobject obj) {
    return ToJStringArray(env, multiplayer->NetPlayGetPublicRooms());
}

JNIEXPORT jint JNICALL Java_org_citra_citra_1emu_utils_NetPlayManager_netPlayCreateRoom(
    JNIEnv* env, [[maybe_unused]] jobject obj, jstring ipaddress, jint port, jstring username,
    jstring preferedGameName, jlong preferedGameId, jstring password, jstring room_name,
    jint max_players) {
    return static_cast<jint>(multiplayer->NetPlayCreateRoom(
        GetJString(env, ipaddress), port, GetJString(env, username),
        GetJString(env, preferedGameName), preferedGameId, GetJString(env, password),
        GetJString(env, room_name), max_players));
}

JNIEXPORT jint JNICALL Java_org_citra_citra_1emu_utils_NetPlayManager_netPlayJoinRoom(
    JNIEnv* env, [[maybe_unused]] jobject obj, jstring ipaddress, jint port, jstring username,
    jstring password) {
    return static_cast<jint>(multiplayer->NetPlayJoinRoom(
        GetJString(env, ipaddress), port, GetJString(env, username), GetJString(env, password)));
}

JNIEXPORT jobjectArray JNICALL Java_org_citra_citra_1emu_utils_NetPlayManager_netPlayRoomInfo(
    JNIEnv* env, [[maybe_unused]] jobject obj) {
    return ToJStringArray(env, multiplayer->NetPlayRoomInfo());
}

JNIEXPORT jboolean JNICALL Java_org_citra_citra_1emu_utils_NetPlayManager_netPlayIsJoined(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jobject obj) {
    return multiplayer->NetPlayIsJoined();
}

JNIEXPORT jboolean JNICALL Java_org_citra_citra_1emu_utils_NetPlayManager_netPlayIsHostedRoom(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jobject obj) {
    return multiplayer->NetPlayIsHostedRoom();
}

JNIEXPORT void JNICALL Java_org_citra_citra_1emu_utils_NetPlayManager_netPlaySendMessage(
    JNIEnv* env, [[maybe_unused]] jobject obj, jstring msg) {
    multiplayer->NetPlaySendMessage(GetJString(env, msg));
}

JNIEXPORT void JNICALL Java_org_citra_citra_1emu_utils_NetPlayManager_netPlayKickUser(
    JNIEnv* env, [[maybe_unused]] jobject obj, jstring username) {
    multiplayer->NetPlayKickUser(GetJString(env, username));
}

JNIEXPORT void JNICALL Java_org_citra_citra_1emu_utils_NetPlayManager_netPlayLeaveRoom(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jobject obj) {
    multiplayer->NetPlayLeaveRoom();
}

JNIEXPORT jboolean JNICALL Java_org_citra_citra_1emu_utils_NetPlayManager_netPlayIsModerator(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jobject obj) {
    return multiplayer->NetPlayIsModerator();
}

JNIEXPORT jobjectArray JNICALL Java_org_citra_citra_1emu_utils_NetPlayManager_netPlayGetBanList(
    JNIEnv* env, [[maybe_unused]] jobject obj) {
    return ToJStringArray(env, multiplayer->NetPlayGetBanList());
}

JNIEXPORT void JNICALL Java_org_citra_citra_1emu_utils_NetPlayManager_netPlayBanUser(
    JNIEnv* env, [[maybe_unused]] jobject obj, jstring username) {
    multiplayer->NetPlayBanUser(GetJString(env, username));
}

JNIEXPORT void JNICALL Java_org_citra_citra_1emu_utils_NetPlayManager_netPlayUnbanUser(
    JNIEnv* env, [[maybe_unused]] jobject obj, jstring username) {
    multiplayer->NetPlayUnbanUser(GetJString(env, username));
}

JNIEXPORT jboolean JNICALL Java_org_citra_citra_1emu_NativeLibrary_recoverCia(
    JNIEnv* env, jobject, jstring journal) {
    std::unique_lock lock{title_gate, std::try_to_lock};
    if (!lock) return JNI_FALSE;
    std::scoped_lock publish{publication_gate};
    cia_journal = GetJString(env, journal);
    return RecoverTitles();
}

JNIEXPORT jstring JNICALL Java_org_citra_citra_1emu_NativeLibrary_inspectCia(
    JNIEnv* env, jobject, jstring path) {
    std::scoped_lock publish{publication_gate};
    return ToJString(env, Service::AM::InspectCIA(GetJString(env, path)));
}

JNIEXPORT jstring JNICALL Java_org_citra_citra_1emu_utils_CiaInstallWorker_installCIA(
    JNIEnv* env, jobject jobj, jstring jpath, jstring expected, jstring journal, jstring token) {
    using namespace Service::AM;
    std::unique_lock lock{title_gate, std::try_to_lock};
    if (!lock || game_requests.load()) return env->NewStringUTF("playing");
    if (cia_journal.empty() || cia_journal != GetJString(env, journal))
        return env->NewStringUTF("directory");
    std::unique_lock publish{publication_gate};
    if (!RecoverTitles())
        return env->NewStringUTF("recovery");
    publish.unlock();
    const char* failure = nullptr;
    const auto report = [&](jlong done, jlong total) {
        if (game_requests.load()) {
            failure = "playing";
            return false;
        }
        return env->CallBooleanMethod(jobj, IDCache::GetCiaInstallHelperSetProgress(), done, total) ==
               JNI_TRUE;
    };
    const InstallControl control{
        .expected = GetJString(env, expected),
        // The worker can start before any game or settings screen publishes global settings.
        .compress = Config{}.CompressCiaInstalls(),
        .progress = report,
        .journal = cia_journal,
        .token = GetJString(env, token),
        .enter_commit = [&] { publish.lock(); return report(-1, -1); },
        .error = [&](const char* reason) { failure = reason; }};
    const auto result = InstallCIA(GetJString(env, jpath), nullptr, &control);
    if (InstallTransaction::Pending(cia_journal)) {
        if (!publish.owns_lock()) publish.lock();
        cia_recovery_needed = true;
        pending_title = 0; // Re-evaluate the scope under both locks at the next recovery.
        if (!env->ExceptionCheck()) return env->NewStringUTF("recovery");
    }
    if (env->ExceptionCheck()) return nullptr;
    if (failure) return env->NewStringUTF(failure);
    switch (result) {
    case InstallStatus::Success: return env->NewStringUTF("ok");
    case InstallStatus::ErrorInvalid: return env->NewStringUTF("invalid");
    case InstallStatus::ErrorEncrypted: return env->NewStringUTF("encrypted");
    case InstallStatus::ErrorFailedToOpenFile:
    case InstallStatus::ErrorFileNotFound: return env->NewStringUTF("read");
    default: return env->NewStringUTF("failed");
    }
}

static jobjectArray BuildSavestateInfoArray(JNIEnv* env, u64 movie_id,
                                            const std::vector<Core::SaveStateInfo>& savestates) {
    const jclass date_class = env->FindClass("java/util/Date");
    const auto date_constructor = env->GetMethodID(date_class, "<init>", "(J)V");

    const jclass savestate_info_class = IDCache::GetSavestateInfoClass();
    const auto slot_field = env->GetFieldID(savestate_info_class, "slot", "I");
    const auto date_field = env->GetFieldID(savestate_info_class, "time", "Ljava/util/Date;");
    const auto movie_field = env->GetFieldID(savestate_info_class, "movieId", "J");
    const auto token_field = env->GetFieldID(savestate_info_class, "token", "J");
    const auto unavailable_field = env->GetFieldID(savestate_info_class, "unavailable", "Z");
    const auto mismatch_field = env->GetFieldID(savestate_info_class, "buildMismatch", "Z");
    const auto revision_field = env->GetFieldID(savestate_info_class, "revisionMismatch", "Z");
    const auto risk_flags_field = env->GetFieldID(savestate_info_class, "riskFlags", "I");
    const auto warning_summary_field =
        env->GetFieldID(savestate_info_class, "warningSummary", "Ljava/lang/String;");

    const jobjectArray array =
        env->NewObjectArray(static_cast<jsize>(savestates.size()), savestate_info_class, nullptr);
    for (std::size_t i = 0; i < savestates.size(); ++i) {
        const jobject object = env->AllocObject(savestate_info_class);
        env->SetIntField(object, slot_field, static_cast<jint>(savestates[i].slot));
        env->SetLongField(object, movie_field, static_cast<jlong>(movie_id));
        env->SetLongField(object, token_field, static_cast<jlong>(savestates[i].token));
        env->SetBooleanField(object, unavailable_field, savestates[i].unavailable);
        env->SetBooleanField(object, revision_field,
                             savestates[i].status == Core::SaveStateInfo::ValidationStatus::RevisionMismatch);
        env->SetBooleanField(object, mismatch_field,
                             savestates[i].status == Core::SaveStateInfo::ValidationStatus::BuildMismatch);
        env->SetObjectField(object, date_field,
                            env->NewObject(date_class, date_constructor,
                                           static_cast<jlong>(savestates[i].time * 1000)));
        env->SetIntField(object, risk_flags_field, static_cast<jint>(savestates[i].risk_flags));
        env->SetObjectField(object, warning_summary_field,
                            ToJString(env, savestates[i].warning_summary));

        env->SetObjectArrayElement(array, i, object);
    }
    return array;
}

jobjectArray Java_org_citra_citra_1emu_NativeLibrary_getSavestateInfo(
    JNIEnv* env, [[maybe_unused]] jobject obj, jboolean quick_only) {
    const Core::System& system{Core::System::GetInstance()};
    if (!system.IsPoweredOn()) {
        return nullptr;
    }

    const u64 title_id = Core::running_title_id.load();
    if (!title_id) {
        return nullptr;
    }

    const auto movie_id = system.Movie().GetCurrentMovieID();
    const auto savestates = Core::ListSaveStates(title_id, movie_id, true, quick_only);
    return BuildSavestateInfoArray(env, movie_id, savestates);
}

jobjectArray Java_org_citra_citra_1emu_NativeLibrary_getSavestateInfoForTitle(
    JNIEnv* env, [[maybe_unused]] jobject obj, jlong title_id) {
    if (title_id == 0) {
        return nullptr;
    }
    const auto savestates = Core::ListSaveStates(static_cast<u64>(title_id), 0, true);
    return BuildSavestateInfoArray(env, 0, savestates);
}

jboolean Java_org_citra_citra_1emu_NativeLibrary_deleteSaveState(
    JNIEnv*, jobject, jlong title_id, jlong movie_id, jint request, jlong expected, jlong generation) {
    auto& system = Core::System::GetInstance();
    if (generation == 0) {
        // The library lists only non-movie states, outside a running game.
        if (movie_id != 0 || Core::running_title_id.load() != 0) {
            return false;
        }
    } else if (!state_requests_ready || stop_run ||
               Core::running_title_id.load() != static_cast<u64>(title_id) ||
               system.StateGeneration() != static_cast<u64>(generation) ||
               system.Movie().GetCurrentMovieID() != static_cast<u64>(movie_id) ||
               system.HasPendingSave()) {
        return false;
    }
    return Core::DeleteSaveState(title_id, movie_id, request, expected);
}

jlong Java_org_citra_citra_1emu_NativeLibrary_getStateGeneration(JNIEnv*, jobject) {
    return static_cast<jlong>(Core::System::GetInstance().StateGeneration());
}

static bool RequestState(Core::System::Signal signal, jint slot, jlong expected, jlong generation,
                         bool manual_pause = false) {
    std::lock_guard lock(paused_mutex);
    if (!state_requests_ready || stop_run ||
        (pause_emulation && !(manual_pause && signal == Core::System::Signal::Save))) {
        return false;
    }
    const bool accepted =
        Core::System::GetInstance().SendSignal(signal, slot, expected, generation, manual_pause);
    if (accepted && pause_emulation) {
        running_cv.notify_one();
    }
    return accepted;
}

jboolean Java_org_citra_citra_1emu_NativeLibrary_nativeSaveState(
    JNIEnv*, jobject, jint slot, jlong expected, jlong generation, jboolean manual_pause) {
    return RequestState(Core::System::Signal::Save, slot, expected, generation, manual_pause);
}

jboolean Java_org_citra_citra_1emu_NativeLibrary_nativeLoadState(
    JNIEnv*, jobject, jint slot, jlong expected, jlong generation) {
    return RequestState(Core::System::Signal::Load, slot, expected, generation);
}

void Java_org_citra_citra_1emu_NativeLibrary_logDeviceInfo([[maybe_unused]] JNIEnv* env,
                                                           [[maybe_unused]] jobject obj) {
    LOG_INFO(Frontend, "Azahar Version: {} | {}-{}", Common::g_build_fullname, Common::g_scm_branch,
             Common::g_scm_desc);
    LOG_INFO(Frontend, "Host CPU: {}", Common::GetCPUCaps().cpu_string);
    // There is no decent way to get the OS version, so we log the API level instead.
    LOG_INFO(Frontend, "Host OS: Android API level {}", android_get_device_api_level());
}

jboolean Java_org_citra_citra_1emu_NativeLibrary_isFullConsoleLinked(JNIEnv* env, jobject obj) {
    return HW::UniqueData::IsFullConsoleLinked();
}

void Java_org_citra_citra_1emu_NativeLibrary_unlinkConsole(JNIEnv* env, jobject obj) {
    HW::UniqueData::UnlinkConsole();
}

void Java_org_citra_citra_1emu_NativeLibrary_setTemporaryFrameLimit(JNIEnv* env, jobject obj,
                                                                    jdouble speed) {
    Settings::SetTemporaryFrameLimit(speed);
}

void Java_org_citra_citra_1emu_NativeLibrary_disableTemporaryFrameLimit(JNIEnv* env, jobject obj) {
    Settings::ResetTemporaryFrameLimit();
}

void Java_org_citra_citra_1emu_NativeLibrary_playTimeManagerInit(JNIEnv*, jobject, jboolean active) {
    std::scoped_lock lock{play_time_mutex};
    if (!active) {
        play_time_manager.reset();
    } else if (!play_time_manager) {
        play_time_manager = std::make_unique<PlayTime::PlayTimeManager>();
    }
}

jlong Java_org_citra_citra_1emu_NativeLibrary_playTimeManagerGetPlayTime(JNIEnv* env, jobject obj,
                                                                         jlong title_id) {
    std::scoped_lock lock{play_time_mutex};
    return play_time_manager ? static_cast<jlong>(play_time_manager->GetPlayTime(title_id)) : 0;
}

void Java_org_citra_citra_1emu_NativeLibrary_setInsertedCartridge(JNIEnv* env, jobject obj,
                                                                  jstring path) {
    std::scoped_lock guard{cartridge_mutex};
    inserted_cartridge = GetJString(env, path);
}

jboolean Java_org_citra_citra_1emu_NativeLibrary_uninstallTitle(JNIEnv* env, jobject obj,
                                                                jlong j_titleid, jint j_mediatype) {
    std::unique_lock lock{title_gate, std::try_to_lock};
    if (!lock || game_requests.load() || !j_titleid) return JNI_FALSE;
    std::scoped_lock publish{publication_gate};
    if (cia_recovery_needed || Service::AM::InstallTransaction::Pending(cia_journal))
        return JNI_FALSE;
    const auto titleid = static_cast<u64>(j_titleid);
    const auto result =
        Service::AM::UninstallProgram(static_cast<Service::FS::MediaType>(j_mediatype), titleid);
    if (result.IsError()) {
        LOG_ERROR(Frontend, "Failed to uninstall '{}': 0x{:08X}", std::to_string(titleid),
                  result.raw);
        return false;
    }
    return true;
}

jboolean Java_org_citra_citra_1emu_NativeLibrary_nativeFileExists(JNIEnv* env, jobject obj,
                                                                  jstring j_path) {
    const auto path = GetJString(env, j_path);
    return FileUtil::Exists(path);
}

jboolean Java_org_citra_citra_1emu_NativeLibrary_deleteVulkanShaderCache(JNIEnv*, jobject,
                                                                         jlong title_id) {
    std::unique_lock lock{title_gate, std::try_to_lock};
    if (!lock || game_requests.load() || !title_id) return JNI_FALSE;
    const auto dir = AppStorage::VulkanDir();
    bool ok = true;
    for (const std::string_view type : {"vs", "fs", "gs", "pl"}) {
        const auto stem = fmt::format("{}transferable/{:016X}_{}", dir, title_id, type);
        // Remove recovery candidates before the primary, so a partial reset
        // cannot silently promote an older cache on next launch.
        bool cleared = true;
        for (const auto suffix : {"_temp.vkch", ".vkch.bak", ".vkch.bad"})
            cleared &= FileUtil::Delete(stem + suffix);
        if (type == "pl") {
            for (const auto suffix : {"_temp.vkch.interrupted", ".vkch.bak.interrupted",
                                      ".vkch.interrupted"}) {
                cleared &= FileUtil::Delete(stem + suffix);
            }
        }
        ok &= cleared && FileUtil::Delete(stem + ".vkch");
    }
    const auto pipeline = dir + "pipeline";
    if (FileUtil::Exists(pipeline)) {
        const auto prefix = fmt::format("{:016X}-", title_id);
        ok &= FileUtil::ForeachDirectoryEntry(
            nullptr, pipeline, [&](u64*, const std::string& directory, const std::string& name) {
                if (name.starts_with(prefix))
                    ok &= FileUtil::Delete(directory + DIR_SEP + name);
                return true;
            });
    }
    return ok;
}

void JNICALL Java_org_citra_citra_1emu_NativeLibrary_addDefaultSetting(JNIEnv* env, jobject obj,
                                                                       jstring key, jstring value) {
    Config::AddDefaultSettingValue(GetJString(env, key), GetJString(env, value));
}

void JNICALL Java_org_citra_citra_1emu_NativeLibrary_setBundledModsRoot(JNIEnv* env,
                                                                        [[maybe_unused]] jobject obj,
                                                                        jstring root) {
    FileSys::BundledMods::SetRoot(GetJString(env, root));
}

jstring JNICALL Java_org_citra_citra_1emu_NativeLibrary_takeBundledModNotice(
    JNIEnv* env, [[maybe_unused]] jobject obj) {
    return ToJString(env, FileSys::BundledMods::TakeNotice());
}

} // extern "C"
