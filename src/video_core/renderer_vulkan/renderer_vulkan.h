// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <array>
#include <chrono>
#include <optional>
#include <string>
#include <vector>
#include "common/common_types.h"
#include "common/math_util.h"
#include "video_core/renderer_base.h"
#ifdef HAVE_LIBRETRO
#include "citra_libretro/libretro_vk.h"
#else
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_present_window.h"
#endif
#include "video_core/renderer_vulkan/vk_display_policy.h"
#include "video_core/renderer_vulkan/vk_present_scale_policy.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_render_manager.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_preset.h"

namespace Core {
class System;
}

namespace Memory {
class MemorySystem;
}

namespace Pica {
class PicaCore;
}

namespace Layout {
struct FramebufferLayout;
}

namespace VideoCore {
class GPU;
}

namespace Vulkan {

struct TextureInfo {
    vk::Image image;
    vk::ImageView image_view;
    VmaAllocation allocation;
};

struct ScreenInfo {
    TextureInfo texture;
    Common::Rectangle<f32> texcoords;
    vk::ImageView image_view;
    /// Pixels of the image the view is of
    u32 image_width{};
    u32 image_height{};
    /// That image and its format, where it is one of the game's (in the general layout)
    vk::Image image{};
    vk::Format format{vk::Format::eUndefined};
    /// Whether the image is already the way the screen is shown, at the size it is shown at (a
    /// shader preset's)
    bool upright{};
    bool preset_portrait{};
};

struct PresentUniformData {
    std::array<f32, 4 * 4> modelview;
    /// The part of the image that is the screen: its lowest and highest coordinates
    Common::Vec4f screen_area;
    /// Its size in pixels, and that of a pixel
    Common::Vec4f image_size;
    int screen_id_l = 0;
    int screen_id_r = 0;
    /// The pixels of the frame the screen is drawn on, along its 240 and along its length
    float output_rows = 0.0f;
    int reverse_interlaced = 0;
    /// Of the upscalers, from 0 to 2
    float edge_sharpness = 0.0f;
    float output_columns = 0.0f;
    /// For a post-processing shader: 1 for the second of the two pictures of a side by side
    /// mode, 0 otherwise
    int layer = 0;
};
static_assert(sizeof(PresentUniformData) == 124,
              "PresentUniformData does not structure in shader!");

class RendererVulkan : public VideoCore::RendererBase {
    static constexpr std::size_t PRESENT_PIPELINES = 11;
    /// Of those, the ones that enlarge a screen with Snapdragon Game Super Resolution
    static constexpr u32 SGSR_PIPELINE = 3;
    static constexpr u32 SGSR_EDGE_PIPELINE = 4;
    /// and the lighter ones
    static constexpr u32 LIGHT_PIPELINE = 5;
    static constexpr u32 CUBIC_PIPELINE = 6;
    /// The one for a screen shown smaller than its image: every pixel of the display the average
    /// of the image's pixels it covers (Settings::screen_supersampling)
    static constexpr u32 AREA_PIPELINE = 7;
    static constexpr u32 SMOOTH_PIPELINE = 8;
    /// The post-processing shader of the user's choice, and the one for anaglyph 3D (from the
    /// "shaders" folder of the user directory, see VideoCore::GetPostProcessingShaderList). Without
    /// one, or where it does not compile, their pipelines are null.
    static constexpr u32 CUSTOM_PIPELINE = 9;
    static constexpr u32 CUSTOM_ANAGLYPH_PIPELINE = 10;

public:
    explicit RendererVulkan(Core::System& system, Pica::PicaCore& pica, Frontend::EmuWindow& window,
                            Frontend::EmuWindow* secondary_window);
    ~RendererVulkan() override;

    [[nodiscard]] VideoCore::RasterizerInterface* Rasterizer() override {
        return &rasterizer;
    }

    void NotifySurfaceChanged(bool second) override;

    void ResetPresentation() override;
    void SwapBuffers() override;
    void ComposeFrame(u64 vblank) override;
    std::chrono::nanoseconds DisplayRefreshPeriod() const override {
        return main_present_window.RefreshPeriod();
    }
    void SetImagePeriod(double nanoseconds) override {
        main_present_window.SetImagePeriod(nanoseconds);
    }
    bool ComposesApart() const override {
        return true;
    }
    void TryPresent(int timeout_ms, bool is_secondary) override {}

private:
    /// The pipeline the screens are drawn with in that 3D mode, where nothing enlarges them
    u32 PipelineFor(Settings::StereoRenderOption render_3d) const;
    /// Compiles the post-processing shaders the settings name, where they changed
    void LoadCustomShaders();
    void CompileShaders();
    void BuildLayouts();
    void BuildPipelines();
    void ShutdownRenderer();
    /// Scaling and custom shaders may fall back to the default display pipeline.
    bool BuildPresentPair(u32 index);
    vk::Pipeline BuildPresentPipeline(u32 index, bool blends) const;
    void CreateFillTexture(TextureInfo& texture);
    void ConfigureRenderPipeline();
    /// Tells the rasterizer which shape the top screen is shown in, for the game's picture to be
    /// drawn for it (Pica::PicaCore::WideScales)
    void UpdateWideFactor(const Layout::FramebufferLayout& main_layout, bool secondary_visible);
    /// Composes the image of the VBlank `composing_vblank` and hands it to the window
    void Compose();
    u64 composing_vblank{};
    /// By how many degrees the frame being drawn is turned, see Swapchain::GetPreRotation
    u32 frame_rotation{};
    /// The frame the screens are being drawn into. One that gets its image of the display on the
    /// render thread (PresentWindow::GetRenderFrame) may come to have none: what is recorded to
    /// draw into it looks at its framebuffer when it is carried out, and does nothing without.
    const Frame* drawn_frame{};
    void PrepareRendertarget();
    void LimitFramesAheadOfGpu() override;
    bool AlwaysLimitsFramesAheadOfGpu() const override;
    std::optional<std::chrono::nanoseconds> TakeGpuTime(bool wanted) override;
    void RenderScreenshot();
    void RenderScreenshotWithStagingCopy();
    bool TryRenderScreenshotWithHostMemory();
    /// Begins the drawing of the frame. Without `clear` only the given parts of it are cleared.
    void PrepareDraw(Frame* frame, const Layout::FramebufferLayout& layout, bool clear,
                     std::vector<vk::ClearRect> parts_to_clear);
    /// For native output: the share of the layout's size the screens shown in it take up in
    /// the game's own pixels, the larger where they differ
    float NativeScale(const Layout::FramebufferLayout& layout) const;
    bool RenderToWindow(PresentWindow& window, const Layout::FramebufferLayout& layout);
    bool RenderSecondaryWindow();

    void DrawScreens(Frame* frame, const Layout::FramebufferLayout& layout, bool secondary);
    void DrawBottomScreen(const Layout::FramebufferLayout& layout,
                          const Common::Rectangle<u32>& bottom_screen);

    void DrawTopScreen(const Layout::FramebufferLayout& layout,
                       const Common::Rectangle<u32>& top_screen);
    /// A null set means the previous draw already bound this sampler.
    vk::DescriptorSet PresentSet(bool linear);
    u32 ChoosePresentPipeline(u32 screen_id, PresentScalePolicy::Decision& decision) const;
    void DrawSingleScreen(u32 screen_id, float x, float y, float w, float h,
                          Layout::DisplayOrientation orientation, std::optional<u32> right_eye = {});

    void ApplySecondLayerOpacity(float alpha);

    /// What of the frame the screens of the layout leave free, as rectangles. Nothing if that is to be
    /// taken as not known.
    std::optional<std::vector<vk::ClearRect>> UncoveredParts(
        const Frame& frame, const Layout::FramebufferLayout& layout) const;

    /// Every so many VBlanks: what the GPU does, and what of it is showing frames, in the log
    void ReportGpuTime(bool secondary_visible);

    void DrawCursor(const Layout::FramebufferLayout& layout);

    /// Loads the RetroArch shader preset the settings name, where it changed
    void LoadShaderPreset();
    /// Runs the shader preset over the screens the layout shows, into images of the size they
    /// are drawn at, and puts those in the screens' place (restored after drawing)
    void RunShaderPresets(const Frame& frame, const Layout::FramebufferLayout& layout);

    void LoadFBToScreenInfo(const Pica::FramebufferConfig& framebuffer, u32 index);
    void FillScreen(Common::Vec3<u8> color, ScreenInfo& screen);

private:
    Memory::MemorySystem& memory;
    Pica::PicaCore& pica;

#ifdef HAVE_LIBRETRO
    LibRetroVKInstance instance;
#else
    Instance instance;
#endif
    Scheduler scheduler;
    RenderManager renderpass_cache;
    PresentWindow main_present_window;
    StreamBuffer vertex_buffer;
    DescriptorUpdateQueue update_queue;
    RasterizerVulkan rasterizer;
    std::unique_ptr<PresentWindow> secondary_present_window_ptr;
    DescriptorHeap present_heap;
    vk::UniquePipelineLayout present_pipeline_layout;
    /// With blending, and without it
    std::array<vk::Pipeline, PRESENT_PIPELINES> present_pipelines{};
    std::array<vk::Pipeline, PRESENT_PIPELINES> opaque_present_pipelines{};
    /// Whether what is drawn now lets through what is below it
    bool layer_blends{};
    /// Rebuilt for each window. Most frames need only one set for all drawn screens.
    std::array<vk::DescriptorSet, 2> present_sets{};
    vk::DescriptorSet bound_present_set{};
    Common::Vec2f output_scale{};
    PresentScalePolicy present_scale;
    /// Pipeline switches since the last report
    PipelineCache::SwitchCounts report_switches{};
    RasterizerVulkan::LightingLookups report_lookups{};
    RasterizerVulkan::FragmentShaderChanges report_fs_changes{};
    GpuSpanMeter draw_meter;
    std::vector<GpuPassMeter::Sum> reported_passes;
    std::chrono::nanoseconds reported_busy{};
    std::array<GpuSpanMeter::Sum, GpuSpanMeter::KINDS> reported_draws{};
    std::array<GpuSpanMeter::Sum, 2> reported_copies{};
    u32 report_vblanks{};
    std::chrono::steady_clock::time_point report_start{};
    std::chrono::steady_clock::time_point last_composition{};
    std::chrono::steady_clock::duration longest_interval{};
    PipelineCache::SwitchCounts interval_counts{};
    u32 interval_end{};
    u64 interval_queued{};
    u64 interval_submitted{};
    u64 interval_completed{};
    u32 retired_timed_passes{};
    std::array<vk::ShaderModule, PRESENT_PIPELINES> present_shaders{};
    std::array<vk::Sampler, 2> present_samplers{};
    vk::ShaderModule present_vertex_shader{};
    u32 current_pipeline = 0;
    /// The names of the post-processing shaders that were loaded (or not found or failed), for
    /// CUSTOM_PIPELINE and CUSTOM_ANAGLYPH_PIPELINE; empty for the built-in ones. And their text.
    std::array<std::string, 2> custom_shader_names;
    std::array<std::string, 2> custom_shader_sources;
    /// RetroArch shader presets
    std::unique_ptr<ShaderPresetRunner> preset_runner;

    std::array<ScreenInfo, 3> screen_infos{};
    std::array<DisplayPolicy, 3> display_policies{};
    PresentUniformData draw_info{};
    vk::ClearColorValue clear_color{};

    vk::ShaderModule cursor_vertex_shader{};
    vk::ShaderModule cursor_fragment_shader{};
    vk::Pipeline cursor_pipeline{};
    vk::UniquePipelineLayout cursor_pipeline_layout{};
    /// The factor last given to the rasterizer for a top screen shown at another shape than
    /// the console's, for saying so when it changes
    f32 last_wide_factor{1.f};
    u64 previous_game_frame_tick{};
};

} // namespace Vulkan
