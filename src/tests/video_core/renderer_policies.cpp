// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <bit>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <random>
#include <set>
#include <catch2/catch_test_macros.hpp>
#include <nihstro/shader_bytecode.h>
#include "common/hacks/hack_manager.h"
#include "common/scope_exit.h"
#include "core/frontend/image_interface.h"
#include "video_core/custom_textures/custom_tex_manager.h"
#include "video_core/heuristics/blur_target_policy.h"
#include "video_core/heuristics/cnn_atlas_policy.h"
#include "video_core/heuristics/font_atlas_policy.h"
#include "video_core/texture_filters/gp_cnn.h"
#include "video_core/heuristics/downscaled_target_policy.h"
#include "video_core/heuristics/late_readback_policy.h"
#include "video_core/heuristics/pacing_policy.h"
#include "video_core/heuristics/resolution_policy.h"
#include "video_core/heuristics/presentation_policy.h"
#include "video_core/utils.h"
#include "video_core/heuristics/secondary_output_policy.h"
#include "video_core/heuristics/scale_policy.h"
#include "video_core/heuristics/subpixel_cull_policy.h"
#include "video_core/heuristics/sprite_content_policy.h"
#include "video_core/heuristics/sprite_policy.h"
#include "video_core/heuristics/texture_sampling.h"
#include "video_core/heuristics/texture_upload_policy.h"
#include "video_core/liveness/column_use.h"
#include "video_core/liveness/memory_ranges.h"
#include "video_core/pica/regs_external.h"
#include "video_core/pica/shader_setup.h"
#include "video_core/renderer_vulkan/ui_hd.h"
#include "video_core/renderer_vulkan/vk_cache_load_policy.h"
#include "video_core/renderer_vulkan/vk_clear_substitution.h"
#include "video_core/renderer_vulkan/vk_compiler_worker_policy.h"
#include "video_core/renderer_vulkan/vk_small_draw_policy.h"
#include "video_core/renderer_vulkan/vk_depth_first_policy.h"
#include "video_core/renderer_vulkan/vk_display_policy.h"
#include "video_core/renderer_vulkan/vk_image_reuse_policy.h"
#include "video_core/renderer_vulkan/vk_output_policy.h"
#include "video_core/renderer_vulkan/vk_present_scale_policy.h"
#include "video_core/renderer_vulkan/vk_in_place_policy.h"
#include "video_core/renderer_vulkan/vk_memory_budget_policy.h"
#include "video_core/renderer_vulkan/vk_render_pass_policy.h"
#include "video_core/renderer_vulkan/vk_resource_pool_policy.h"
#include "video_core/renderer_vulkan/vk_stand_in_config.h"
#include "video_core/shader/generator/glsl_fs_shader_gen.h"
#include "video_core/shader/generator/ravu_lite.h"
#include "video_core/shader/generator/glsl_shader_gen.h"
#include "video_core/shader/generator/spv_fs_interface.h"
#include "video_core/shader/generator/shader_gen.h"
#include "video_core/shader/generator/spv_vs_shader_gen.h"

namespace {

TEST_CASE("Interrupted pipeline warmup isolates only derived files", "[video_core][warmup]") {
    using Policy = Vulkan::CacheLoadPolicy;
    struct Storage {
        std::set<std::string> names{"driver", "pl", "pl.bak", "vs", "other"};
        std::string fail;
        bool Exists(const std::string& path) const { return names.contains(path); }
        bool Create(const std::string& path) { return fail != path && names.insert(path).second; }
        bool Remove(const std::string& path) { return fail != path && names.erase(path); }
        bool Rename(const std::string& src, const std::string& dst) {
            return fail != dst && !Exists(dst) && Remove(src) && Create(dst);
        }
    } storage;
    const auto begin = [&] {
        return Policy::Begin(storage, "loading", [] {
            return std::array<std::string, 4>{"driver", "legacy", "pl", "pl.bak"};
        });
    };
    storage.fail = "loading";
    CHECK(begin() == Policy::Mode::MemoryOnly);
    CHECK(storage.Exists("driver"));
    storage.fail.clear();
    REQUIRE(begin() == Policy::Mode::Normal);
    REQUIRE(storage.Exists("pl"));
    SECTION("A second interruption must not rotate or lose the first backup") {
        REQUIRE(begin() == Policy::Mode::Rebuild);
        CHECK(storage.Exists("pl.bak.interrupted"));
        CHECK_FALSE(storage.Exists("pl"));
        CHECK_FALSE(storage.Exists("legacy.interrupted"));
        const auto isolated = storage.names;
        CHECK(begin() == Policy::Mode::MemoryOnly);
        CHECK(storage.names == isolated);
        REQUIRE(storage.Remove("loading.retry"));
        CHECK(begin() == Policy::Mode::Normal);
    }
    SECTION("Interrupted rename leaves the remaining files alone") {
        storage.fail = "pl.interrupted";
        CHECK(begin() == Policy::Mode::MemoryOnly);
        CHECK(storage.Exists("pl"));
        CHECK(storage.Exists("driver.interrupted"));
        CHECK(begin() == Policy::Mode::MemoryOnly);
    }
    SECTION("Cannot rotate a stale backup") {
        storage.Create("driver.interrupted");
        storage.fail = "driver.interrupted";
        CHECK(begin() == Policy::Mode::MemoryOnly);
        CHECK(storage.Exists("driver"));
    }
    CHECK(storage.Exists("vs"));
    CHECK(storage.Exists("other"));
}

// SPIR-V 1.3 instruction encoding. Skip operands to avoid counting literal constants as opcodes.
static std::pair<unsigned, unsigned> MathOps(const std::vector<u32>& words) {
    unsigned dots = 0, precise = 0;
    for (std::size_t i = 5; i < words.size();) {
        const u32 length = words[i] >> 16;
        const u32 opcode = words[i] & 0xffff;
        if (!length || length > words.size() - i) {
            FAIL("Malformed SPIR-V instruction");
        }
        dots += opcode == 148; // OpDot
        precise += opcode == 71 && length >= 3 && words[i + 2] == 42; // OpDecorate NoContraction
        i += length;
    }
    return {dots, precise};
}

TEST_CASE("Precise depth math leaves viewport and interpolated W paths intact",
          "[video_core][precision]") {
    using namespace Pica::Shader;
    Pica::RegsInternal regs{};
    regs.lighting.disable.Assign(1);
    FSConfig config{regs};
    Profile profile{};
    profile.is_vulkan = 1;
    const auto generate = [&] {
        return Generator::SPIRV::GenerateFragmentShader(config, profile, false);
    };
    config.framebuffer.depth_from_viewport.Assign(0);
    config.framebuffer.depthmap_enable.Assign(Pica::RasterizerRegs::ZBuffering);
    const auto fast = generate();
    REQUIRE_FALSE(fast.empty());
    profile.vk_precise_math = 1;
    const auto precise = generate();
    CHECK(MathOps(precise).second == MathOps(fast).second + 2);
    if (const char* dir = std::getenv("AZAHAR_DUMP_TEST_SPV"); dir && *dir) {
        std::ofstream(std::string(dir) + "/fs_precise.spv", std::ios::binary)
            .write(reinterpret_cast<const char*>(precise.data()), precise.size() * sizeof(u32));
    }
    for (const bool viewport : {false, true}) {
        config.framebuffer.depth_from_viewport.Assign(viewport);
        config.framebuffer.depthmap_enable.Assign(Pica::RasterizerRegs::WBuffering);
        profile.vk_precise_math = 0;
        const auto reference = generate();
        profile.vk_precise_math = 1;
        CHECK(generate() == reference);
    }
}

TEST_CASE("Facial seam compatibility uses the existing shader profile only for known titles",
          "[video_core]") {
    const auto accurate = [](u64 title, bool requested) {
        return Common::Hacks::hack_manager.OverrideBooleanSetting(
            Common::Hacks::HackType::ACCURATE_MULTIPLICATION, title, requested);
    };
    for (const bool requested : {false, true}) {
        CHECK(accurate(0x0004000000078B00ULL, requested));
        CHECK(accurate(0x0004000000033500ULL, requested)); // existing Ocarina of Time override
        CHECK(accurate(0x000400000011D700ULL, requested) == requested);
        CHECK(accurate(0, requested) == requested);
    }
}

TEST_CASE("Present filtering is local to each screen and viewport", "[video_core][scaling]") {
    using Policy = Vulkan::PresentScalePolicy;
    using Filter = Policy::Filter;
    const auto select = [](float width, float height, Filter scaler, bool average,
                           bool linear = false) {
        return Policy::Choose(1600.f, 960.f, width, height, scaler, average, linear);
    };
    // MuMu 1600x900, 4x rendering. Picking SGSR must leave both unscaled samplers alone.
    CHECK(select(1180, 708, Filter::SGSR, false).filter == Filter::Nearest);
    const auto bottom = Policy::Choose(1280, 960, 420, 315, Filter::Hidden, false, false);
    CHECK(bottom.filter == Filter::Nearest);
    CHECK_FALSE(bottom.linear);
    // At 2x the upper screen grows and the lower one shrinks.
    const auto top = Policy::Choose(800, 480, 1180, 708, Filter::SGSR, true, false);
    CHECK(top.filter == Filter::SGSR);
    CHECK(top.linear);
    CHECK(Policy::Choose(640, 480, 420, 315, Filter::Hidden, true, false).filter == Filter::Area);
    // A disabled bottom scaler or unavailable pipeline must respect the user's sampler.
    CHECK(select(3200, 1920, Filter::Hidden, true).filter == Filter::Nearest);
    CHECK(select(3200, 1920, Filter::Hidden, true, true).filter == Filter::Linear);
    CHECK(select(3200, 1920, Filter::Smooth, false).linear);
    CHECK(select(3200, 1920, Filter::Smooth, false).filter == Filter::Smooth);
    // A full-size view and a half-width stereo eye can use the same image.
    CHECK_FALSE(select(1600, 960, Filter::Hidden, true).linear);
    const auto half = select(800, 960, Filter::Hidden, true);
    CHECK(half.filter == Filter::Area);
    CHECK(half.linear);
    // Preserve axis pairing for portrait / stretched views, even if the longer axis changes.
    CHECK(select(1500, 1800, Filter::Edge, true).filter == Filter::Area);
    CHECK(select(1500, 1800, Filter::Edge, false).filter == Filter::Nearest);
    CHECK(select(1600, 1920, Filter::Cubic, false).filter == Filter::Nearest);
    CHECK(Policy::Choose(960, 1600, 1800, 1500, Filter::Hidden, true, true).filter == Filter::Area);
    CHECK(Policy::Choose(1, 1, 400, 240, Filter::Light, true, true).filter == Filter::Linear);
    CHECK(select(0, 0, Filter::Light, true).filter == Filter::Nearest);
    CHECK(select(1632, 980, Filter::Light, true).filter == Filter::Nearest);
    CHECK(select(1633, 980, Filter::Light, true).filter == Filter::Light);
    CHECK(Policy::Choose(102, 102, 100, 100, Filter::Light, true, true).filter == Filter::Linear);
    CHECK(Policy::Choose(103, 102, 100, 100, Filter::Light, true, true).filter == Filter::Area);
}

TEST_CASE("Presentation reports actual filters without carrying previous frames", "[video_core][scaling]") {
    using Policy = Vulkan::PresentScalePolicy;
    using Filter = Policy::Filter;
    Policy frame;
    frame.Include(false, Filter::SGSR);
    frame.Include(false, Filter::SGSR);
    frame.Include(true, Filter::Area);
    CHECK(frame.Packed() == 0x0703);
    frame.Include(false, Filter::Linear);
    CHECK(frame.Packed() == 0x070a);
    frame.Reset();
    CHECK(frame.Packed() == 0);
    frame.Include(true, Filter::Smooth);
    CHECK(frame.Packed() == 0x0b00);
}

TEST_CASE("Only oversized filtered textures fall back to native scale", "[video_core]") {
    using Scale = Common::ResolutionScale;
    using Policy = VideoCore::ScalePolicy;
    const auto high = Scale::Whole(18);
    CHECK(Policy::TextureScale(high, 1024, 512, 16384).IsNative());
    CHECK(Policy::TextureScale(high, 512, 1024, 16384).IsNative());
    CHECK(Policy::TextureScale(high, 1024, 1024, 18432) == high);
    CHECK(Policy::TextureScale(high, 512, 512, 16384) == high);
    CHECK(Policy::TextureScale(Scale::FromSteps(65), 1024, 8, 16384).IsNative());
    CHECK(Policy::TextureScale(Scale::Whole(16), 1024, 8, 16384) == Scale::Whole(16));
}

TEST_CASE("Display rejects incomplete registers before the cache and retries once", "[video_core]") {
    using Policy = Vulkan::DisplayPolicy;
    using Error = Policy::Error;
    Policy top, bottom;
    unsigned lookups = 0;
    bool available = true;
    const auto lookup = [&](unsigned pitch) {
        CHECK(pitch == 240);
        ++lookups;
        return available;
    };
    const Policy::Input valid{240, 400, 720, 3, 720 * 400, 4096};
    auto bad = valid;
    bad.available = 0;
    auto result = top.Resolve(bad, lookup);
    CHECK(result.error == Error::Address);
    CHECK(result.retry);
    CHECK(result.report);
    CHECK_FALSE(top.Resolve(bad, lookup).retry);
    CHECK_FALSE(top.Resolve(bad, lookup).report);
    CHECK(bottom.Resolve(bad, lookup).retry);
    bad = valid;
    bad.width = 0;
    CHECK(top.Resolve(bad, lookup).error == Error::Extent);
    bad = valid;
    bad.height = 0;
    CHECK(top.Resolve(bad, lookup).error == Error::Extent);
    bad = valid;
    bad.bpp = 0;
    CHECK(top.Resolve(bad, lookup).error == Error::Format);
    for (const auto stride : {0u, 719u, 717u}) {
        bad = valid;
        bad.stride = stride;
        CHECK(top.Resolve(bad, lookup).error == Error::Stride);
    }
    bad = valid;
    --bad.available;
    CHECK(top.Resolve(bad, lookup).error == Error::Address);
    bad = valid;
    bad.limit = 399;
    CHECK(top.Resolve(bad, lookup).error == Error::Extent);
    bad = valid;
    bad.stride = 0xC0000000u;
    CHECK(top.Resolve(bad, lookup).error == Error::Extent);
    CHECK(lookups == 0);
    CHECK(top.Resolve(valid, lookup).error == Error::None);
    available = false;
    result = top.Resolve(valid, lookup);
    CHECK(result.error == Error::Surface);
    CHECK(result.retry);
    CHECK_FALSE(top.Resolve(valid, lookup).retry);
    top.Filled();
    result = top.Resolve(valid, lookup);
    CHECK(result.retry);
    CHECK_FALSE(result.report);
    available = true;
    bad = valid;
    bad.width = 320; // Preserve the rasterizer's crop to pitch.
    CHECK(top.Resolve(bad, lookup).error == Error::None);
    CHECK(lookups == 5);
    top.Reset();
    available = false;
    CHECK(top.Resolve(valid, lookup).report);
}

TEST_CASE("Combined settings changes always invalidate filtered or custom uploads", "[video_core]") {
    using Policy = VideoCore::ScalePolicy;
    using Drop = Policy::Invalidation;
    CHECK(Policy::SettingsChange{}.Required() == Drop::None);
    Policy::SettingsChange change{.scale = true};
    CHECK(change.Required() == Drop::KeepNative);
    change.filter = true;
    CHECK(change.Required() == Drop::All);
    change.scale = false;
    CHECK(change.Required() == Drop::All);
    change = {.scale = true, .samples = true};
    CHECK(change.Required() == Drop::All);
    change = {.scale = true, .textures = true};
    CHECK(change.Required() == Drop::All);
    change = {.scale = true, .custom_or_filtered = true};
    CHECK(change.Required() == Drop::All);
}

TEST_CASE("Display transfer range includes skew before downsampling", "[video_core]") {
    constexpr PAddr base = 0x18000000;
    Pica::DisplayTransferConfig config{};
    config.output_address = base / 8;
    config.input_width.Assign(256);
    config.output_width.Assign(240);
    config.output_height.Assign(16);
    config.output_format.Assign(Pica::PixelFormat::RGBA8);
    const auto plain = config.GetTransferOutput();
    CHECK(plain.addr == base);
    CHECK(plain.size == 15360);
    config.flip_vertically.Assign(1);
    CHECK(config.GetTransferOutput().addr == base);
    config.flip_vertically.Assign(0);
    config.crop_input_lines.Assign(1);
    CHECK(config.GetTransferOutput().addr == base);
    config.flip_vertically.Assign(1);
    const auto flipped = config.GetTransferOutput();
    CHECK(flipped.addr == base + 960);
    CHECK(flipped.addr + flipped.size == base + 16320);
    config.scaling.Assign(config.ScaleX);
    const auto half = config.GetTransferOutput();
    CHECK(half.addr == flipped.addr);
    CHECK(half.width == 120);
    CHECK(half.height == 16);
    CHECK(half.size == 7680);
    config.scaling.Assign(config.ScaleXY);
    const auto quarter = config.GetTransferOutput();
    CHECK(quarter.addr == flipped.addr);
    CHECK(quarter.height == 8);
    CHECK(quarter.size == 3840);
    config.output_height.Assign(0);
    CHECK(config.GetTransferOutput().addr == base);
    config.output_height.Assign(16);
    config.is_texture_copy.Assign(1);
    config.texture_copy.size = 31;
    CHECK(config.GetTransferOutput().addr == base);
    CHECK(config.GetTransferOutput().size == 16);
}

TEST_CASE("Late readback submits each image revision once per permit", "[video_core]") {
    VideoCore::LateReadbackPolicy::Download download;
    CHECK(download.Begin(23));
    for (int frame = 0; frame < 30; ++frame) {
        CHECK_FALSE(download.Begin(23));
    }
    CHECK(download.Begin(24));
    CHECK_FALSE(download.Begin(24));
    // A clear followed by redraw may replace the surface with the same modification tick.
    download.Reset();
    CHECK(download.Begin(24));
}

TEST_CASE("Partial display tiles cover the last Morton write and preserve gaps", "[video_core]") {
    Pica::DisplayTransferConfig config{};
    config.input_width.Assign(8);
    config.output_width.Assign(8);
    config.output_height.Assign(8);
    config.output_format.Assign(Pica::PixelFormat::RGBA8);
    config.dont_swizzle.Assign(1);
    config.scaling.Assign(config.ScaleX);
    const auto cropped = config.GetTransferOutput();
    CHECK(cropped.size == 128);
    CHECK(cropped.extent == 192);
    CHECK(cropped.partial_tiles);
    CHECK(config.SupportsSoftwareTransfer());
    config.dont_swizzle.Assign(0);
    CHECK_FALSE(config.GetTransferOutput().partial_tiles);
    CHECK(config.GetTransferOutput().extent == 128);
    config.input_linear.Assign(1);
    CHECK_FALSE(config.SupportsSoftwareTransfer());
    CHECK(config.GetTransferOutput().partial_tiles);
    CHECK(config.GetTransferOutput().extent == 256);

    // For narrow strides, a row near the end of the previous tile can extend
    // beyond the last row. Compare against every software byte offset.
    for (u32 width = 1; width <= 17; ++width) {
        for (u32 height = 1; height <= 17; ++height) {
            u32 end = 0;
            for (u32 y = 0; y < height; ++y) {
                for (u32 x = 0; x < width; ++x) {
                    end = std::max(end, (y & ~7u) * width * 4 +
                                            VideoCore::GetMortonOffset(x, y, 4) + 4);
                }
            }
            const auto out =
                VideoCore::DisplayOutput(0, width, width, height, 4, false, false, false, true);
            CHECK(out.extent == end);
            CHECK(out.partial_tiles == (((width | height) & 7u) != 0));
        }
    }
}

TEST_CASE("Idle image trimming preserves the same reserve ratios across Vulkan tiers",
          "[video_core][image_reuse]") {
    using namespace Vulkan::ImagePoolPolicy;
    const Time now = Time{} + Thresholds::IDLE;
    for (Size capacity : {16 * MiB, 32 * MiB, 64 * MiB}) {
        const Size minimum = capacity + capacity * 3 / 8;
        CHECK(CanTrim(2, minimum, now, {}, now, false, capacity));
        CHECK_FALSE(CanTrim(2, minimum - 1, now, {}, now, false, capacity));
        CHECK_FALSE(CanTrim(1, minimum, now, {}, now, false, capacity));
        CHECK_FALSE(CanTrim(2, minimum, now, {}, now, true, capacity));
        CHECK_FALSE(CanTrim(2, minimum, now, now, now, false, capacity));
        CHECK_FALSE(CanTrim(2, minimum, now, {}, now + Thresholds::COOLDOWN, false, capacity));
        CHECK(MinFreeRange(capacity) == capacity / 4);
    }
}

TEST_CASE("Vulkan image prefetch accounts for fragmented large targets",
          "[video_core][image_reuse]") {
    using namespace Vulkan::ImagePoolPolicy;
    struct Block {
        Size used;
        Size miss_size{};
        Size miss_alignment{};
    };
    SECTION("Budget tiers use the actual allocation size for reserve and fragmentation") {
        for (Size capacity : {16 * MiB, 32 * MiB, 64 * MiB}) {
            const Size request = capacity / 2;
            Block small[] = {{capacity / 2 + 1}, {capacity / 2 + 1}, {capacity / 2 + 1}};
            CHECK(Reserve(1, false, capacity) == capacity / 2);
            CHECK(Reserve(1, true, capacity) == capacity / 4);
            CHECK(Vulkan::ImageReusePolicy::NeedsBlock(small, capacity, request, 4096, false, capacity));
            small[2].used = 0;
            CHECK_FALSE(Vulkan::ImageReusePolicy::NeedsBlock(small, capacity, request, 4096, false, capacity));
        }
    }
    constexpr Size target = 25720 * 1024;
    Block blocks[] = {{44 * MiB}, {44 * MiB}, {32 * MiB, target, 4096}, {32 * MiB}};
    const auto needs = [&](Size size, bool compact = false) {
        Size available = 0;
        for (const auto& block : blocks) {
            available += BlockBytes - block.used;
        }
        return Vulkan::ImageReusePolicy::NeedsBlock(blocks, available, size, 4096, compact);
    };
    // One plausible slot despite 104 MiB free. Avoid an extra speculative block.
    CHECK_FALSE(needs(target));
    CHECK_FALSE(needs(target, true));
    CHECK_FALSE(needs(4 * MiB));
    blocks[3].used = 44 * MiB;
    CHECK(needs(target));
    CHECK(needs(target, true));
    blocks[2] = {32 * MiB};
    blocks[3] = {32 * MiB};
    CHECK_FALSE(needs(target));
    blocks[2] = {44 * MiB};
    blocks[3] = {0};
    CHECK_FALSE(needs(target));
}

TEST_CASE("Vulkan empty image blocks bridge only known fragmentation", "[video_core][image_reuse]") {
    using Policy = Vulkan::ImageReusePolicy;
    using namespace Vulkan::ImagePoolPolicy;
    // A known failed fit is conclusive only for an equal or more demanding request.
    CHECK(Policy::CannotFit(8 * MiB, 0, 0, 10 * MiB, 4096));
    CHECK_FALSE(Policy::CannotFit(10 * MiB, 0, 0, 10 * MiB, 4096));
    CHECK(Policy::CannotFit(32 * MiB, 10 * MiB, 4096, 10 * MiB, 4096));
    CHECK(Policy::CannotFit(32 * MiB, 10 * MiB, 4096, 11 * MiB, 16384));
    CHECK_FALSE(Policy::CannotFit(32 * MiB, 10 * MiB, 4096, 9 * MiB, 4096));
    CHECK_FALSE(Policy::CannotFit(32 * MiB, 10 * MiB, 16384, 10 * MiB, 4096));
    CHECK_FALSE(Policy::CannotFit(32 * MiB, 0, 0, 10 * MiB, 4096));

    Policy policy;
    const Time start = Clock::now();
    CHECK_FALSE(policy.Release(start, 1, false).defer);
    policy.Defer(start);
    const auto burst = policy.Release(start + std::chrono::milliseconds{2340}, 1, false);
    CHECK(burst.defer);
    CHECK(burst.until == start + Policy::Thresholds::BURST);
    CHECK_FALSE(policy.Release(burst.until, 1, false).defer);
    CHECK_FALSE(policy.Release(start, 2, false).defer);
    CHECK_FALSE(policy.Release(start, 1, true).defer);
    policy.Reset();
    CHECK_FALSE(policy.Release(start, 1, false).defer);
}

TEST_CASE("Vulkan background compiler pools respect the Android low RAM boundary",
          "[video_core][compiler_workers]") {
    using Policy = Vulkan::CompilerWorkerPolicy;
    for (const long page_size : {4096L, 16384L, 65536L}) {
        const long pages = static_cast<long>((4ULL << 30) / page_size);
        CHECK(Policy::Resolve(8, pages, page_size).workers_per_pool == 2);
        CHECK(Policy::Resolve(8, pages, page_size).limited);
        CHECK(Policy::Resolve(6, pages - 1, page_size).workers_per_pool == 2);
        CHECK(Policy::Resolve(8, pages + 1, page_size).workers_per_pool == 4);
        CHECK_FALSE(Policy::Resolve(8, pages + 1, page_size).limited);
    }

    for (const unsigned cores : {0U, 1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U, 12U}) {
        const auto normal = std::max(cores, 2U) / 2;
        CHECK(Policy::Resolve(cores, 0, 0).workers_per_pool == normal);
        CHECK(Policy::Resolve(cores, -1, 4096).workers_per_pool == normal);
        CHECK(Policy::Resolve(cores, 1048576, -1).workers_per_pool == normal);
        const auto low = Policy::Resolve(cores, 524288, 4096);
        CHECK(low.workers_per_pool == std::min(normal, 2U));
        CHECK(low.limited == (normal > 2));
    }
}

TEST_CASE("Vulkan resource reuse checks refreshed progress and wraps safely", "[video_core]") {
    using Policy = Vulkan::ResourcePoolPolicy;
    const std::array<u64, 4> ticks{4, 8, 6, 9};
    unsigned refreshes = 0;
    const auto refresh = [&] {
        ++refreshes;
        return u64{6};
    };
    CHECK(Policy::FindFree(ticks, 0, 4, refresh) == 0u);
    CHECK(refreshes == 0);
    // Search the tail with the refreshed value before wrapping to slot 0.
    CHECK(Policy::FindFree(ticks, 1, 5, refresh) == 2u);
    CHECK(Policy::FindFree(ticks, 3, 3, refresh) == 0u);
    CHECK(Policy::FindFree(ticks, 3, 6, refresh) == 0u);
    CHECK(refreshes == 3);
    CHECK_FALSE(Policy::FindFree({}, 0, 5, refresh));
    const std::array<u64, 4> busy{7, 8, 9, 10};
    CHECK_FALSE(Policy::FindFree(busy, 2, 5, refresh));
    CHECK_FALSE(Policy::FindFree(busy, 2, 6, refresh));
    CHECK(refreshes == 6);
}

TEST_CASE("Vulkan descriptor allocation bounds retries and stops on faults", "[video_core]") {
    using Policy = Vulkan::ResourcePoolPolicy;
    using Result = Policy::Allocation;
    std::size_t attempts = 0;
    const auto check = [&](std::size_t index) {
        CHECK(index == attempts);
        ++attempts;
    };
    const bool succeeded = Policy::AllocateBatch(2, [&](std::size_t i) {
        check(i);
        return i < 2 ? Result::Exhausted : Result::Success;
    });
    CHECK(succeeded);
    CHECK(attempts == 3);
    attempts = 0;
    const bool exhausted = Policy::AllocateBatch(2, [&](std::size_t i) {
        check(i);
        return Result::Exhausted;
    });
    CHECK_FALSE(exhausted);
    CHECK(attempts == 3);
    attempts = 0;
    const bool failed = Policy::AllocateBatch(2, [&](std::size_t i) {
        check(i);
        return Result::Failed;
    });
    CHECK_FALSE(failed);
    CHECK(attempts == 1);
}

TEST_CASE("Android output ignores transient reductions but preserves detail", "[video_core]") {
    using Policy = Vulkan::OutputPolicy;
    using Mode = Policy::Mode;
    Policy policy;
    const auto resize = [&](unsigned from, unsigned to, bool changed = false) {
        return policy.Recreate(from, to, changed, Mode::Fifo, Mode::Fifo);
    };
    CHECK_FALSE(resize(0, 1024));
    CHECK_FALSE(resize(0, 1024));
    CHECK_FALSE(resize(0, 0));
    CHECK_FALSE(resize(0, 1024));
    policy.Reset();
    CHECK_FALSE(resize(3000, 2000));
    CHECK_FALSE(resize(3000, 2000));
    CHECK(resize(3000, 2000));
    policy.Reset();
    CHECK_FALSE(resize(1000, 1020));
    CHECK_FALSE(resize(1020, 1000));
    CHECK(resize(1000, 1021));
    CHECK(resize(1000, 0));
    CHECK(resize(0, 1024, true));
    CHECK_FALSE(resize(1024, 1024, true));
    CHECK(resize(0, 0, true));
    CHECK(resize(1024, 0, true));
}

TEST_CASE("Vulkan turbo follows supported modes after sustained changes", "[video_core]") {
    using Policy = Vulkan::OutputPolicy;
    using Mode = Policy::Mode;
    CHECK(Policy::Preferred(true, 100, false, true, true) == Mode::Fifo);
    CHECK(Policy::Preferred(true, 50, false, false, true) == Mode::Fifo);
    CHECK(Policy::Preferred(true, 200, false, true, true) == Mode::Mailbox);
    CHECK(Policy::Preferred(true, 0, false, true, false) == Mode::Immediate);
    CHECK(Policy::Preferred(true, 100, true, false, true) == Mode::Mailbox);
    CHECK(Policy::Preferred(false, 100, false, true, true) == Mode::Immediate);
    CHECK(Policy::Preferred(false, 100, false, false, true) == Mode::Mailbox);
    CHECK(Policy::Preferred(false, 0, false, false, false) == Mode::Fifo);
    Policy policy;
    const auto change = [&](Mode from, Mode to) {
        return policy.Recreate(0, 0, false, from, to);
    };
    CHECK_FALSE(change(Mode::Fifo, Mode::Immediate));
    CHECK_FALSE(change(Mode::Fifo, Mode::Fifo));
    CHECK_FALSE(change(Mode::Fifo, Mode::Mailbox));
    policy.Reset();
    for (unsigned i = 1; i < Policy::Thresholds::MODE_FRAMES; ++i) {
        CHECK_FALSE(change(Mode::Fifo, Mode::Mailbox));
    }
    CHECK(change(Mode::Fifo, Mode::Mailbox));
    policy.Reset();
    for (unsigned i = 1; i < Policy::Thresholds::MODE_FRAMES; ++i) {
        CHECK_FALSE(change(Mode::Mailbox, Mode::Fifo));
    }
    CHECK(change(Mode::Mailbox, Mode::Fifo));
}

TEST_CASE("Dynamic lower display keeps its output independent of cache scale", "[video_core]") {
    using Policy = VideoCore::SecondaryOutputPolicy;
    CHECK(Policy::UseStableOutput(true, false, true, true));
    CHECK_FALSE(Policy::UseStableOutput(false, false, true, true));
    CHECK_FALSE(Policy::UseStableOutput(true, true, true, true));
    CHECK_FALSE(Policy::UseStableOutput(true, true, false, true));
    CHECK_FALSE(Policy::UseStableOutput(true, false, false, true));
    CHECK_FALSE(Policy::UseStableOutput(true, false, true, false));
}

TEST_CASE("DepthFirstPolicy A/B trial turns, win margin, and loss backoff", "[video_core]") {
    using Policy = Vulkan::DepthFirstPolicy;
    using T = Policy::Thresholds;
    Policy policy;

    const u64 fb = 0x18000000ULL;
    const u64 area = 0x0000000000F00190ULL;

    SECTION("Only arm the pass meter for the framebuffer entering or running a trial") {
        CHECK_FALSE(policy.NeedsTiming(fb));
        for (u64 frame = 1; frame <= T::WARM_FRAMES; ++frame) {
            CHECK_FALSE(policy.NeedsTiming(fb));
            policy.TargetFor(fb, area, frame).eligible = 53;
        }
        // An immediate render pass starts before the first draw advances the target.
        CHECK(policy.NeedsTiming(fb));
        CHECK_FALSE(policy.NeedsTiming(fb + 1));
        auto frame = u64{T::WARM_FRAMES} + 1;
        for (u32 i = 0; i < T::TRIAL_FRAMES; ++i, ++frame) {
            auto& target = policy.TargetFor(fb, area, frame);
            target.eligible = 53;
            CHECK(policy.NeedsTiming(fb));
            policy.NotePassTime(fb, target.on_now, target.on_now ? 5'250'000 : 4'710'000, 1);
        }
        CHECK_FALSE(policy.TargetFor(fb, area, frame).on_now);
        CHECK_FALSE(policy.NeedsTiming(fb));
        policy.Reset();
        CHECK_FALSE(policy.NeedsTiming(fb));
    }

    SECTION("Evicted or reset targets do not keep timing enabled") {
        auto& first = policy.TargetFor(fb, area, 1);
        first.state = Policy::Target::State::Trying;
        CHECK(policy.NeedsTiming(fb));
        for (u64 i = 1; i <= policy.Targets().size(); ++i)
            policy.TargetFor(fb + i, area, i + 1);
        CHECK_FALSE(policy.NeedsTiming(fb));
        policy.TargetFor(fb, area, 20).state = Policy::Target::State::Trying;
        policy.Reset();
        CHECK_FALSE(policy.NeedsTiming(fb));
    }

    SECTION("A disappearing viewport cannot leave a shared framebuffer timed") {
        for (const auto stop : {T::WARM_FRAMES - 1, T::WARM_FRAMES, T::WARM_FRAMES + 1,
                                T::WARM_FRAMES + T::TRIAL_FRAMES}) {
            for (const bool reverse : {false, true}) {
                CAPTURE(stop, reverse);
                policy.Reset();
                u32 timed{};
                for (u64 frame = 1; frame <= 900; ++frame) {
                    const bool measure = policy.NeedsTiming(fb);
                    timed += measure;
                    if (reverse && frame <= stop) {
                        policy.TargetFor(fb, area + 1, frame).eligible = 66;
                    }
                    auto& active = policy.TargetFor(fb, area, frame);
                    active.eligible = 66;
                    if (!reverse && frame <= stop) {
                        policy.TargetFor(fb, area + 1, frame).eligible = 66;
                    }
                    if (measure) {
                        policy.NotePassTime(fb, active.on_now, active.on_now ? 4680 : 5420, 1);
                    }
                    policy.EndFrame(frame);
                }
                CHECK(timed == T::TRIAL_FRAMES + 1);
                CHECK(policy.Known(fb, area, 900)->on_now);
                CHECK_FALSE(policy.Known(fb, area + 1, 900));
                CHECK_FALSE(policy.NeedsTiming(fb));
            }
        }
    }

    SECTION("Timing follows the latest active views, including alternating framebuffers") {
        auto& old = policy.TargetFor(fb, area, 1);
        old.state = Policy::Target::State::Trying;
        auto& active = policy.TargetFor(fb, area + 1, 1);
        active.state = Policy::Target::State::Off;
        CHECK(policy.NeedsTiming(fb));
        policy.TargetFor(fb + 1, area, 2);
        CHECK(policy.NeedsTiming(fb));
        policy.TargetFor(fb, area + 1, 3);
        CHECK_FALSE(policy.NeedsTiming(fb));
        policy.NotePassTime(fb, false, 5000, 1);
        CHECK(old.passes[0] == 0);
        CHECK(policy.TargetFor(fb, area + 2, 3).state == Policy::Target::State::Off);
        active.state = Policy::Target::State::Trying;
        policy.EndFrame(3 + T::WAIT_FRAMES);
        CHECK(policy.NeedsTiming(fb));
        policy.EndFrame(4 + T::WAIT_FRAMES);
        CHECK_FALSE(policy.NeedsTiming(fb));
        CHECK_FALSE(policy.Known(fb, area + 1, 4 + T::WAIT_FRAMES));
    }

    SECTION("Warm-up stays off, then runs balanced (with, without, without, with) trial and keeps winner") {
        // Warm-up frames (1..WARM_FRAMES): must stay off.
        u64 frame = 1;
        for (; frame <= T::WARM_FRAMES; frame++) {
            auto& target = policy.TargetFor(fb, area, frame);
            target.eligible = 20;
            CHECK(target.state == Policy::Target::State::Off);
            CHECK_FALSE(target.on_now);
        }

        // Trial turns (32 frames): turns 0 and 3 ON, turns 1 and 2 OFF.
        for (u32 trial_frame = 1; trial_frame <= T::TRIAL_FRAMES; trial_frame++, frame++) {
            auto& target = policy.TargetFor(fb, area, frame);
            target.eligible = 20;
            CHECK(target.state == Policy::Target::State::Trying);
            const u32 turn = (trial_frame - 1) / T::TURN_FRAMES;
            const bool expected_on = (turn == 0 || turn == 3);
            CHECK(target.on_now == expected_on);
            // Report GPU pass time: 5.5 ms with depth-first vs. 6.3 ms without (>3% win).
            policy.NotePassTime(fb, expected_on, expected_on ? 5'500'000ULL : 6'300'000ULL, 1);
        }

        // Next frame after trial finishes: decides On and holds for HOLD_FRAMES.
        auto& decided = policy.TargetFor(fb, area, frame);
        CHECK(decided.state == Policy::Target::State::On);
        CHECK_FALSE(policy.NeedsTiming(fb));
        CHECK(decided.on_now);
        CHECK(decided.hold == T::HOLD_FRAMES);
    }

    SECTION("Small or negative gain leaves depth-first off and doubles hold backoff") {
        u64 frame = 1;
        for (; frame <= T::WARM_FRAMES; frame++) {
            policy.TargetFor(fb, area, frame).eligible = 20;
        }
        // Trial where depth-first is only 1% faster (below 3% WIN_RATIO margin).
        for (u32 i = 0; i < T::TRIAL_FRAMES; i++, frame++) {
            auto& target = policy.TargetFor(fb, area, frame);
            target.eligible = 20;
            policy.NotePassTime(fb, target.on_now, target.on_now ? 6'000'000ULL : 6'050'000ULL, 1);
        }
        auto& decided = policy.TargetFor(fb, area, frame);
        CHECK(decided.state == Policy::Target::State::Off);
        CHECK_FALSE(decided.on_now);
        CHECK(decided.hold == T::HOLD_FRAMES);

        // Advance through hold period and lose a second trial -> hold doubles.
        const u32 first_hold = decided.hold;
        for (u32 i = 0; i < first_hold; i++) {
            frame++;
            policy.TargetFor(fb, area, frame).eligible = 20;
        }
        for (u32 i = 0; i < T::TRIAL_FRAMES; i++) {
            frame++;
            auto& target = policy.TargetFor(fb, area, frame);
            target.eligible = 20;
            policy.NotePassTime(fb, target.on_now, target.on_now ? 6'500'000ULL : 6'000'000ULL, 1);
        }
        frame++;
        auto& decided2 = policy.TargetFor(fb, area, frame);
        CHECK(decided2.state == Policy::Target::State::Off);
        CHECK(decided2.hold == first_hold * 2);
    }
}

TEST_CASE("MemoryRanges interval merging, cutting, layout compatibility, and line gaps",
          "[video_core]") {
    using namespace VideoCore;
    const u32 colour240 = MemoryLayout::Make(MemoryLayout::Colour, 240, 32);
    const u32 depth240 = MemoryLayout::Make(MemoryLayout::Depth, 240, 24);
    const u32 depth128 = MemoryLayout::Make(MemoryLayout::Depth, 128, 24);
    const u32 tex240 = MemoryLayout::Make(MemoryLayout::Texture, 240, 32);

    SECTION("Merges adjacent/overlapping same-layout ranges and splits on middle Remove") {
        MemoryRanges set;
        set.Add({0x18000000, 0x18001000, colour240});
        set.Add({0x18001000, 0x18002000, colour240});
        CHECK(set.Size() == 1);

        // Middle cut splits into two pieces.
        set.Remove({0x18000800, 0x18001200, 0});
        CHECK(set.Size() == 2);
        CHECK(set.Intersects({0x18000000, 0x18000800, colour240}));
        CHECK_FALSE(set.Intersects({0x18000800, 0x18001200, colour240}));
        CHECK(set.Intersects({0x18001200, 0x18002000, colour240}));

        // Hull spans outer bounds clipped to query.
        const auto hull = set.Hull({0x18000400, 0x18001800, colour240});
        CHECK(hull.start == 0x18000400);
        CHECK(hull.end == 0x18001800);
    }

    SECTION("Layout compatibility: texture matches colour, depth requires matching pixel row layout") {
        MemoryRanges set;
        set.Add({0x18010000, 0x18020000, depth240});
        CHECK_FALSE(set.Intersects({0x18010000, 0x18020000, colour240}));
        CHECK_FALSE(set.Intersects({0x18010000, 0x18020000, depth128}));
        CHECK(set.Intersects({0x18010000, 0x18020000, depth240}));
        CHECK(set.Intersects({0x18010000, 0x18020000, 0})); // raw Bytes always compatible

        MemoryRanges colour_set;
        colour_set.Add({0x18030000, 0x18040000, colour240});
        CHECK(colour_set.Intersects({0x18030000, 0x18040000, tex240}));
    }

    SECTION("Removing outside gapped pieces is a no-op, splitting restores canonical order") {
        MemoryRanges set;
        const LinePattern lines{0x1000, 16, 16};
        const MemoryRange a{0x1000, 0x2000, colour240};
        const MemoryRange b{0x1100, 0x1500, depth240};
        set.Add(a);
        set.Add(b);
        set.RemoveLines(a, lines);
        const auto original = set;
        set.Remove({0x2000, 0x2100});
        CHECK(set == original);
        set.Remove({0x1600, 0x1700});
        MemoryRanges expected;
        expected.Add({0x1000, 0x1600, colour240});
        expected.Add({0x1700, 0x2000, colour240});
        expected.Add(b);
        expected.RemoveLines(a, lines);
        CHECK(set == expected);
    }

    SECTION("RemoveLines leaves gaps that do not intersect identical line-pattern copies") {
        MemoryRanges set;
        set.Add({0x18050000, 0x18060000, colour240});
        const LinePattern pat{0x18050000, 960, 64}; // 240 px RGBA8 + 16 px stride gap
        set.RemoveLines({0x18050000, 0x18060000, colour240}, pat);

        // Same line pattern writes only the already-removed lines -> no intersection.
        CHECK_FALSE(set.IntersectsLines({0x18050000, 0x18060000, colour240}, pat));
        // Whole-range check still sees the remaining gaps.
        CHECK(set.Intersects({0x18050000, 0x18060000, colour240}));
        // A different line pattern still intersects the gaps.
        const LinePattern other_pat{0x18050000, 480, 32};
        CHECK(set.IntersectsLines({0x18050000, 0x18060000, colour240}, other_pat));
    }
}

TEST_CASE("Display writes include strided rows but exclude holes and trailing bytes", "[video_core]") {
    using P = VideoCore::PresentationPolicy;
    CHECK(VideoCore::TextureCopyExtent(48, 32, 16) == 64);
    CHECK(VideoCore::TextureCopyExtent(64, 32, 16) == 80);
    CHECK(VideoCore::TextureCopyExtent(31, 0, 0) == 16);
    CHECK(VideoCore::TextureCopyExtent(0xffffffffu, 16, 16) == 0);
    CHECK(P::Overlaps(68, 32, 100, 16, 16, 16));
    CHECK_FALSE(P::Overlaps(68, 32, 100, 16));
    CHECK_FALSE(P::Overlaps(68, 32, 84, 16, 16, 16));
    CHECK(P::Overlaps(68, 32, 84, 17, 16, 16));
    CHECK(P::Overlaps(68, 48, 131, 1, 32, 16));
    CHECK_FALSE(P::Overlaps(68, 48, 132, 1, 32, 16));
    CHECK_FALSE(P::Overlaps(68, 0, 68, 1));
    CHECK(P::Overlaps(100, 1, 100, 1));
    CHECK_FALSE(P::Overlaps(101, 1, 100, 1));
    CHECK(P::Overlaps(0xfffffff0, 16, 0xffffffff, 1));
}

TEST_CASE("Presentation follows applied screen changes in queue order", "[video_core]") {
    using Policy = VideoCore::PresentationPolicy;
    Policy p;
    CHECK(p.ShouldPresent(true, false, false));
    for (int i = 0; i < 120; ++i) {
        p.NotifyChange(); // A bottom-screen swap without a new top-screen game frame.
        CHECK(p.ShouldPresent(true, false, false));
        CHECK_FALSE(p.ShouldPresent(true, false, false));
    }
    for (int i = 0; i < 120; ++i)
        CHECK_FALSE(p.ShouldPresent(true, false, false));
    CHECK(p.ShouldPresent(true, true, false)); // Secondary display becomes visible.
    p.NotifyChange(); // Surface lost after deciding to present.
    CHECK(p.ShouldPresent(true, false, false));
    CHECK_FALSE(p.ShouldPresent(true, false, false));
    p.NotifyChange(); // Replacement surface, same dimensions.
    CHECK(p.ShouldPresent(true, false, false));
    CHECK(p.ShouldPresent(true, false, true)); // Explicit screenshot or settings change.
    p.Reset();
    CHECK(p.ShouldPresent(true, false, false));
    for (unsigned i = 1; i < Policy::Thresholds::MAX_UNCHANGED_VBLANKS; ++i)
        CHECK_FALSE(p.ShouldPresent(false, false, false));
    CHECK(p.ShouldPresent(false, false, false));
    CHECK(p.ShouldPresent(false, false, false));
    p.NotifyChange();
    CHECK(p.ShouldPresent(false, false, false));
    CHECK_FALSE(p.ShouldPresent(false, false, false));
}

TEST_CASE("PacingPolicy render-ahead detection and hold/release lifecycle", "[video_core]") {
    VideoCore::PacingPolicy pace;
    constexpr PAddr fb0 = 0x18000000;
    constexpr PAddr fb1 = 0x18100000;
    constexpr u32 fb_size = 240 * 400 * 3;
    pace.NoteShown(fb0);
    pace.NoteShown(fb1);

    CHECK(pace.FindShownTarget(fb0, fb_size, fb_size) == fb0);
    CHECK(pace.FindShownTarget(fb1, fb_size, fb_size) == fb1);
    CHECK(pace.FindShownTarget(0x18400000, fb_size, fb_size) == 0);

    // First PERIODS_AHEAD periods that finish 2 images in 1 VBlank build history without holding.
    for (int i = 0; i < VideoCore::PacingPolicy::Thresholds::PERIODS_AHEAD; ++i) {
        pace.NoteFilled(fb0);
        CHECK_FALSE(pace.ShouldHold(fb1, true));
        pace.NoteFilled(fb1);
        pace.EndPeriod();
        pace.ClearFilled();
    }

    // Once history has PERIODS_AHEAD bits set, a second image in one period is held until VBlank.
    pace.NoteFilled(fb0);
    CHECK(pace.ShouldHold(fb1, true));
    CHECK_FALSE(pace.ShouldHold(fb1, false));
    pace.Hold(fb1, 12345);
    CHECK(pace.HasHeld());
    CHECK(pace.HeldDelay() == 12345);

    auto loading = pace;
    loading.SetStride(720);
    for (int i = 0; i < 2; ++i) {
        loading.ResetAll();
        CHECK_FALSE(loading.HasHeld());
        CHECK(loading.HeldDelay() == 0);
        CHECK(loading.Stride() == 0);
        CHECK(loading.FindShownTarget(fb0, fb_size, fb_size) == 0);
        loading.NoteFilled(fb0);
        CHECK_FALSE(loading.ShouldHold(fb1, true));
    }
    pace.EndPeriod();
    pace.ReleaseHeld();
    CHECK_FALSE(pace.HasHeld());

    // ResetTransient clears filled and history when nothing is held.
    pace.ResetTransient();
    pace.NoteFilled(fb0);
    CHECK_FALSE(pace.ShouldHold(fb1, true));
}

TEST_CASE("ColumnUseTracker and DepthUseTracker standalone behavior", "[video_core]") {
    using namespace VideoCore;
    ColumnUseTracker cols;
    const u32 layout = MemoryLayout::Make(MemoryLayout::Colour, 256, 32);
    const MemoryRange fb{0x18000000, 0x18000000 + 256 * 400 * 4, layout};

    // Draw 240 columns in stretch 0 (frames 1..63), then stretch 1 (frame 64) rolls now -> before.
    ColumnUseTracker::DrawKey key{.colour = 0x18000000, .right = 240, .frame = 1};
    CHECK(cols.NoteDraw(key, fb, {}));
    CHECK_FALSE(cols.NoteDraw(key, fb, {})); // exact duplicate fast-path dedup
    CHECK_FALSE(cols.ViewportSpansColumnsInUse(0x18000000, layout, 0, 240.f, 10));

    key.frame = ColumnUseTracker::Thresholds::COLUMN_STRETCH + 2;
    CHECK(cols.NoteDraw(key, fb, {}));
    CHECK(cols.ViewportSpansColumnsInUse(0x18000000, layout, 0, 240.f, key.frame));
    CHECK_FALSE(cols.ViewportSpansColumnsInUse(0x18000000, layout, 0, 200.f, key.frame));

    // A non-draw whole write invalidates the column span until another full stretch elapses.
    cols.NoteWholeWrite({0x18000000, 0x18001000, 0}, key.frame);
    CHECK_FALSE(cols.ViewportSpansColumnsInUse(0x18000000, layout, 0, 240.f, key.frame));

    // DepthUseTracker: pairing one depth buffer with two colour buffers marks it shared for SHARED_FOR frames.
    DepthUseTracker depths;
    CHECK_FALSE(depths.NotePairing(0x18200000, 0x18000000, 10));
    CHECK_FALSE(depths.NotePairing(0x18200000, 0x18000000, 11));
    CHECK(depths.NotePairing(0x18200000, 0x18100000, 12));
    CHECK(depths.NotePairing(0x18200000, 0x18100000, 12 + DepthUseTracker::Thresholds::SHARED_FOR));
    CHECK_FALSE(depths.NotePairing(0x18200000, 0x18100000,
                                   12 + DepthUseTracker::Thresholds::SHARED_FOR + 1));
}

TEST_CASE("Vulkan::ConstantDrawColour static TEV evaluation", "[video_core]") {
    Pica::RegsInternal regs{};
    auto& fb = regs.framebuffer.framebuffer;
    auto& om = regs.framebuffer.output_merger;
    fb.allow_color_write.Assign(1);
    om.red_enable.Assign(1);
    om.green_enable.Assign(1);
    om.blue_enable.Assign(1);
    om.alpha_enable.Assign(1);
    om.logic_op.Assign(Pica::FramebufferRegs::LogicOp::Copy);

    // Stage 0 outputs constant RGBA (0x20, 0x40, 0x60, 0xFF); stages 1..5 pass through Previous.
    auto& s0 = regs.texturing.tev_stage0;
    s0.color_op.Assign(Pica::TexturingRegs::TevStageConfig::Operation::Replace);
    s0.alpha_op.Assign(Pica::TexturingRegs::TevStageConfig::Operation::Replace);
    s0.color_source1.Assign(Pica::TexturingRegs::TevStageConfig::Source::Constant);
    s0.alpha_source1.Assign(Pica::TexturingRegs::TevStageConfig::Source::Constant);
    s0.const_r.Assign(0x20);
    s0.const_g.Assign(0x40);
    s0.const_b.Assign(0x60);
    s0.const_a.Assign(0xFF);
    for (auto* pass : {&regs.texturing.tev_stage1, &regs.texturing.tev_stage2,
                       &regs.texturing.tev_stage3, &regs.texturing.tev_stage4,
                       &regs.texturing.tev_stage5}) {
        pass->color_op.Assign(Pica::TexturingRegs::TevStageConfig::Operation::Replace);
        pass->alpha_op.Assign(Pica::TexturingRegs::TevStageConfig::Operation::Replace);
        pass->color_source1.Assign(Pica::TexturingRegs::TevStageConfig::Source::Previous);
        pass->alpha_source1.Assign(Pica::TexturingRegs::TevStageConfig::Source::Previous);
    }

    u32 why = 0;
    const auto c = Vulkan::ConstantDrawColour(regs, std::nullopt, &why);
    REQUIRE(c.has_value());
    CHECK(*c == std::array<u8, 4>{0x20, 0x40, 0x60, 0xFF});

    // Enabling depth write rejects plain colour clear (reason 5), unless depth_stencil_cleared is true.
    om.depth_write_enable.Assign(1);
    CHECK_FALSE(Vulkan::ConstantDrawColour(regs, std::nullopt, &why, false).has_value());
    CHECK(why == 5);
    CHECK(Vulkan::ConstantDrawColour(regs, std::nullopt, &why, true).has_value());
}

TEST_CASE("ScalePolicy per-screen target attribution, scissor inheritance, and expiry",
          "[video_core]") {
    using namespace VideoCore;
    ScalePolicy policy;
    const Common::ResolutionScale top_scale = Common::ResolutionScale::FromSteps(16);    // 4x
    const Common::ResolutionScale bottom_scale = Common::ResolutionScale::FromSteps(4);  // 1x
    const ScalePolicy::SurfaceInterval rows{0x18000000, 0x1804B000};
    const Common::Rectangle<s32> vp{0, 320, 240, 0};

    // Register top (screen 0) and bottom (screen 1) display buffers.
    policy.NoteShownBuffer(0x18100000, 240 * 400 * 3, 0);
    policy.NoteShownBuffer(0x18200000, 240 * 320 * 3, 1);
    CHECK(policy.ScreenOfBuffer(0x18100000) == 0);
    CHECK(policy.ScreenOfBuffer(0x18200000) == 1);
    CHECK(policy.ScreenOfBuffer(0x18300000) == -1);

    // Frame 1 (initial phase `after == -1`): unmarked use defaults to top_scale, then copy to
    // bottom screen marks it and records `buffer_outs.screen == 1`.
    auto& first_use = policy.NoteTargetUse(0x18000000, 240, 320, 0, vp, vp, [&] { return rows; });
    CHECK(policy.ScaleOf(first_use, top_scale, bottom_scale) == top_scale);
    policy.NoteCopiedOut(rows, 1);
    CHECK(policy.ScaleOf(first_use, top_scale, bottom_scale) == bottom_scale);

    // Frame 2 (steady-state phase `after == 1`): drawn and copied to bottom screen.
    policy.TickFrame(nullptr, top_scale, bottom_scale);
    auto& steady = policy.NoteTargetUse(0x18000000, 240, 320, 0, vp, vp, [&] { return rows; });
    policy.NoteCopiedOut(rows, 1);
    CHECK(policy.ScaleOf(steady, top_scale, bottom_scale) == bottom_scale);

    // A scissored sub-draw inside the steady-state bottom-marked use (`after == 1`) inherits
    // bottom_scale immediately on creation.
    const Common::Rectangle<s32> scissored{16, 200, 200, 16};
    const ScalePolicy::SurfaceInterval sub_rows{0x18002000, 0x18030000};
    auto& sub =
        policy.NoteTargetUse(0x18000000, 240, 320, 0, scissored, vp, [&] { return sub_rows; });
    CHECK(policy.ScaleOf(sub, top_scale, bottom_scale) == bottom_scale);

    // Equal top and bottom scales always return top_scale.
    CHECK(policy.ScaleOf(sub, top_scale, top_scale) == top_scale);

    // After TARGET_USE_MARK_FRAMES + 1 frames without refresh, bottom mark expires back to
    // top_scale.
    for (u64 i = 0; i <= ScalePolicy::Thresholds::TARGET_USE_MARK_FRAMES; ++i) {
        policy.TickFrame(nullptr, top_scale, bottom_scale);
    }
    const auto& refreshed =
        policy.NoteTargetUse(0x18000000, 240, 320, 0, vp, vp, [&] { return rows; });
    CHECK(policy.ScaleOf(refreshed, top_scale, bottom_scale) == top_scale);
}

TEST_CASE("Nested lower viewports retain the current image across menu changes", "[video_core]") {
    using Policy = VideoCore::ScalePolicy;
    using Rect = Common::Rectangle<s32>;
    using Range = Policy::SurfaceInterval;
    using Scale = Common::ResolutionScale;
    constexpr PAddr addr = 0x18000000;
    constexpr Rect full{0, 320, 240, 0};
    constexpr Rect menu{0, 240, 240, 80};
    constexpr Rect partial{0, 360, 240, 160};
    const Range rows{addr, addr + 320 * 240 * 4};
    const Range inner{addr + 80 * 240 * 4, addr + 240 * 240 * 4};
    const Range overlap{addr + 160 * 240 * 4, addr + 360 * 240 * 4};
    const Scale top = Scale::FromSteps(20);
    const Scale bottom = Scale::FromSteps(16);
    Policy policy;
    auto draw = [&](Rect area, Range span, u32 format = 0) -> Policy::TargetUse& {
        return policy.NoteTargetUse(addr, 240, 400, format, area, area, [&] { return span; });
    };
    auto present = [&] {
        policy.NoteCopiedOut(rows, 1);
        policy.TickFrame(nullptr, top, bottom);
    };
    for (int i = 0; i < 3; ++i) {
        draw(full, rows);
        present();
    }
    SECTION("A new and an expired menu each inherit only the current lower parent") {
        for (int i = 0; i < 2; ++i) {
            CHECK(policy.ScaleOf(draw(full, rows), top, bottom) == bottom);
            auto& popup = draw(menu, inner);
            CHECK(policy.ScaleOf(popup, top, bottom) == bottom);
            CHECK(policy.ScaleOf(popup, bottom, top) == top);
            CHECK(policy.ScaleOf(popup, top, top) == top);
            CHECK_FALSE(popup.mixed_scale);
            CHECK(policy.ScaleOf(draw(menu, inner), top, bottom) == bottom);
            CHECK(policy.ScaleOf(draw(full, rows), top, bottom) == bottom);
            present();
            for (u64 j = 0; j <= Policy::Thresholds::TARGET_USE_MARK_FRAMES; ++j) {
                draw(full, rows);
                present();
            }
        }
    }
    SECTION("Uncontained overlap keeps its own scale but needs the other image's contents") {
        draw(full, rows);
        auto& layer = draw(partial, overlap);
        CHECK(policy.ScaleOf(layer, top, bottom) == top);
        CHECK(layer.mixed_scale);
        CHECK(draw(full, rows).mixed_scale);
        CHECK(draw(full, rows).mixed_scale);
    }
    SECTION("An upper mark is never replaced by a provisional lower attribution") {
        draw(full, rows);
        auto& layer = draw(menu, inner);
        layer.marked[0] = layer.used;
        CHECK(policy.ScaleOf(layer, top, bottom) == top);
        draw(full, rows);
        CHECK(draw(menu, inner).mixed_scale);
    }
    SECTION("Other formats, completed transfers and prior frames cannot lend a scale") {
        draw(full, rows);
        CHECK(policy.ScaleOf(draw(menu, inner, 1), top, bottom) == top);
        policy.TickFrame(nullptr, top, bottom);
        CHECK(policy.ScaleOf(draw(menu, inner), top, bottom) == top);
        policy.Reset();
        CHECK_FALSE(draw(menu, inner).mixed_scale);
        CHECK(policy.ScaleOf(draw(menu, inner), top, bottom) == top);
    }
    SECTION("A display transfer ends inheritance in the same frame") {
        draw(full, rows);
        policy.NoteCopiedOut(rows, 1);
        CHECK(policy.ScaleOf(draw(menu, inner), top, bottom) == top);
    }
    SECTION("Eviction cannot retain a parent reference") {
        draw(full, rows);
        for (u32 i = 0; i < Policy::Thresholds::MOST_TARGET_USES + 2; ++i) {
            policy.TickFrame(nullptr, top, bottom);
            draw(menu, inner, i + 1);
        }
        CHECK(policy.ScaleOf(draw(menu, inner), top, bottom) == top);
    }
    SECTION("Only lower transfers sourced at a different upper scale need a snapshot") {
        CHECK(Policy::SnapshotLower(1, top, top, bottom));
        CHECK(Policy::SnapshotLower(1, bottom, bottom, top));
        CHECK_FALSE(Policy::SnapshotLower(1, bottom, top, bottom));
        CHECK_FALSE(Policy::SnapshotLower(1, top, top, top));
        CHECK_FALSE(Policy::SnapshotLower(1, Scale{}, top, bottom));
        CHECK_FALSE(Policy::SnapshotLower(0, top, top, bottom));
        CHECK_FALSE(Policy::SnapshotLower(-1, top, top, bottom));
    }
}

TEST_CASE("ScalePolicy matches display transfers with leading padded rows", "[video_core]") {
    using namespace VideoCore;
    ScalePolicy policy;
    const Common::ResolutionScale top_scale = Common::ResolutionScale::FromSteps(18);   // 4.5x
    const Common::ResolutionScale bottom_scale = Common::ResolutionScale::FromSteps(4); // 1x

    // New Super Mario Bros. 2 transfers 256x416 (0x34000 bytes) starting 16 rows (0x2000 bytes)
    // before the 400 visible rows shown by the top LCD, immediately adjacent to a bottom buffer.
    policy.NoteShownBuffer(0x18002000, 0x32000, 0);
    policy.NoteShownBuffer(0x18036000, 0x32000, 0);
    policy.NoteShownBuffer(0x18068000, 0x28000, 1);

    CHECK(policy.ScreenOfBuffer(ScalePolicy::SurfaceInterval{0x18000000, 0x18034000}) == 0);
    CHECK(policy.ScreenOfBuffer(ScalePolicy::SurfaceInterval{0x18034000, 0x18068000}) == 0);
    CHECK(policy.ScreenOfBuffer(ScalePolicy::SurfaceInterval{0x18068000, 0x18090000}) == 1);

    // Top screen renders into 180B8000 (256x416, visible rows 180BA000..180EBF00), transfers to
    // top display buffer (0x18000000..0x18034000), and then an overlapping slice
    // (180C4000..180EC000) is transferred to the bottom display buffer with no bottom draws.
    // The top target must stay at top_scale rather than being misattributed to bottom_scale.
    const Common::Rectangle<s32> top_vp{0, 400, 240, 0};
    const ScalePolicy::SurfaceInterval top_rows{0x180BA000, 0x180EBF00};
    for (int frame = 0; frame < 5; ++frame) {
        auto& use =
            policy.NoteTargetUse(0x180B8000, 256, 416, 3, top_vp, top_vp, [&] { return top_rows; });
        CHECK(policy.ScaleOf(use, top_scale, bottom_scale) == top_scale);

        const int top_screen =
            policy.ScreenOfBuffer(ScalePolicy::SurfaceInterval{0x18000000, 0x18034000});
        REQUIRE(top_screen == 0);
        policy.NoteCopiedOut(ScalePolicy::SurfaceInterval{0x180B8000, 0x180EC000}, top_screen);

        const int bot_screen =
            policy.ScreenOfBuffer(ScalePolicy::SurfaceInterval{0x18068000, 0x18090000});
        REQUIRE(bot_screen == 1);
        policy.NoteCopiedOut(ScalePolicy::SurfaceInterval{0x180C4000, 0x180EC000}, bot_screen);

        CHECK(policy.ScaleOf(use, top_scale, bottom_scale) == top_scale);
        policy.TickFrame(nullptr, top_scale, bottom_scale);
    }
}

TEST_CASE("External work and draws sharing depth preserve the last pass", "[video_core]") {
    using Policy = Vulkan::DepthStorePolicy;
    Policy policy;
    constexpr u32 address = 0x100000;
    constexpr Vulkan::PassRect full{0, 0, 1200, 2000};
    constexpr u64 image = 1;
    u64 pass = 1;
    for (; pass <= Policy::Thresholds::UNREAD_TO_TRUST; ++pass) {
        const auto state = policy.BeginPass(image, full, false, pass);
        policy.EndPass(image, state.pass_index, full, true, "next", pass);
    }
    const auto last = policy.BeginPass(image, full, false, pass);
    REQUIRE(last.may_omit_store);
    policy.EndPass(image, last.pass_index, full, Policy::PreserveAtBreak(address, 0),
                   "external work", pass);
    CHECK_FALSE(policy.HasLeftUnstored(image));
    policy.NoteExternalRead(image, &full, "a blit", pass);
    CHECK_FALSE(policy.BeginPass(image, full, true, ++pass).loaded_dropped);
    CHECK(Policy::PreserveAtBreak(address, address));
    CHECK_FALSE(Policy::PreserveAtBreak(0, 0));
    CHECK_FALSE(Policy::PreserveAtBreak(0, address));
    CHECK_FALSE(Policy::PreserveAtBreak(address, address * 2));
}

TEST_CASE("DepthStorePolicy unread streak, partial CutOff, miss backoff, and AlwaysStore",
          "[video_core]") {
    using namespace Vulkan;
    DepthStorePolicy policy;
    constexpr u64 IMG = 0xDEADBEEF;
    const PassRect full{0, 0, 240, 400};
    const PassRect top_half{0, 0, 240, 200};
    const PassRect bot_half{0, 200, 240, 200};

    // 1. Warm up UNREAD_TO_TRUST (60) passes that each overwrite without loading.
    u64 pass_num = 1;
    for (u32 i = 0; i < DepthStorePolicy::Thresholds::UNREAD_TO_TRUST; ++i) {
        const auto res = policy.BeginPass(IMG, full, /*loads=*/false, pass_num++);
        CHECK(res.pass_index == 0);
        CHECK_FALSE(res.may_omit_store);
        CHECK_FALSE(res.loaded_dropped);
        policy.EndPass(IMG, res.pass_index, full, /*stored=*/true, "next", pass_num);
    }

    // 2. Pass 61 overwrites pass 60 -> unread reaches 60 -> may_omit_store becomes true!
    const auto omit = policy.BeginPass(IMG, full, /*loads=*/false, pass_num++);
    CHECK(omit.pass_index == 0);
    CHECK(omit.may_omit_store);
    policy.EndPass(IMG, omit.pass_index, full, /*stored=*/false, "end", pass_num);
    CHECK(policy.HasLeftUnstored(IMG, &full));

    // 3. Partial clear of top_half trims dropped rect to bot_half (via RectCutOff).
    policy.NoteCleared(IMG, top_half);
    CHECK_FALSE(policy.HasLeftUnstored(IMG, &top_half));
    CHECK(policy.HasLeftUnstored(IMG, &bot_half));

    // 4. Loading pass + draw testing depth in bot_half triggers first miss -> 60,000-pass backoff!
    const auto load_res = policy.BeginPass(IMG, full, /*loads=*/true, pass_num++);
    CHECK(load_res.loaded_dropped);
    CHECK_FALSE(policy.NoteDepthTested(IMG, full, bot_half, pass_num));
    CHECK(policy.MissCount(IMG) == 1);
    CHECK_FALSE(policy.HasLeftUnstored(IMG));

    // Even after 60 more unread passes, store elision stays blocked during PASSES_AFTER_MISS.
    for (u32 i = 0; i <= DepthStorePolicy::Thresholds::UNREAD_TO_TRUST; ++i) {
        const auto res = policy.BeginPass(IMG, full, /*loads=*/false, pass_num++);
        CHECK_FALSE(res.may_omit_store);
        policy.EndPass(IMG, res.pass_index, full, /*stored=*/true, "next", pass_num);
    }

    // 5. After backoff expires, elision resumes; a 2nd miss disables it permanently.
    pass_num += DepthStorePolicy::Thresholds::PASSES_AFTER_MISS;
    const auto resumed = policy.BeginPass(IMG, full, /*loads=*/false, pass_num++);
    CHECK(resumed.may_omit_store);
    policy.EndPass(IMG, resumed.pass_index, full, /*stored=*/false, "end", pass_num);
    policy.NoteExternalRead(IMG, &full, "blit", pass_num);
    CHECK(policy.MissCount(IMG) == 2);

    // AlwaysStore permanently blocks a fresh image.
    constexpr u64 IMG2 = 0xCAFEBABE;
    CHECK(policy.AlwaysStore(IMG2));
    CHECK_FALSE(policy.AlwaysStore(IMG2));
    for (u32 i = 0; i <= DepthStorePolicy::Thresholds::UNREAD_TO_TRUST; ++i) {
        const auto res = policy.BeginPass(IMG2, full, /*loads=*/false, pass_num++);
        CHECK_FALSE(res.may_omit_store);
        policy.EndPass(IMG2, res.pass_index, full, /*stored=*/true, "next", pass_num);
    }
}

TEST_CASE("PassSuspendPolicy comes-back learning, other_work interruption, and failure backoff",
          "[video_core]") {
    using namespace Vulkan;
    PassSuspendPolicy policy;
    constexpr u64 TARGET = 0x10002;

    CHECK_FALSE(policy.ComesBackTo(TARGET, 10));

    // Interrupted by non-draw work (other_work): does NOT learn comes-back.
    policy.NotePassLeft(TARGET, 10);
    policy.NoteOtherWork();
    policy.NotePassBeginsLoading(TARGET, 15);
    CHECK_FALSE(policy.ComesBackTo(TARGET, 15));

    // Clean leave + reload within COMES_BACK_WITHIN (64) passes: learns comes-back!
    policy.NotePassLeft(TARGET, 20);
    policy.NotePassBeginsLoading(TARGET, 30);
    CHECK(policy.ComesBackTo(TARGET, 30));

    // 3 consecutive wasted suspensions block TARGET for COMES_BACK_BLOCKED_FOR passes.
    policy.NotePassWentOn(TARGET, false, 35);
    CHECK(policy.ComesBackTo(TARGET, 35));
    policy.NotePassWentOn(TARGET, false, 36);
    CHECK(policy.ComesBackTo(TARGET, 36));
    policy.NotePassWentOn(TARGET, false, 37);
    CHECK_FALSE(policy.ComesBackTo(TARGET, 37));

    // Blocked even if it leaves and reloads before COMES_BACK_BLOCKED_FOR elapses.
    policy.NotePassLeft(TARGET, 50);
    policy.NotePassBeginsLoading(TARGET, 55);
    CHECK_FALSE(policy.ComesBackTo(TARGET, 55));

    // After COMES_BACK_BLOCKED_FOR elapses, learning works again.
    const u64 after_block = 37 + PassSuspendPolicy::Thresholds::COMES_BACK_BLOCKED_FOR;
    policy.NotePassLeft(TARGET, after_block);
    policy.NotePassBeginsLoading(TARGET, after_block + 5);
    CHECK(policy.ComesBackTo(TARGET, after_block + 5));
}

TEST_CASE("ResolutionPolicy: overload step-down, roomy step-up, patience doubling, and model flip",
          "[video_core]") {
    using namespace VideoCore;
    using T = ResolutionPolicy::Thresholds;
    ResolutionPolicy policy;
    const auto asked = Common::ResolutionScale::Whole(4); // max reduction = 2 (down to 2x)
    CHECK(ResolutionPolicy::MostReduction(asked) == 2);

    const ResolutionPolicy::WindowMetrics hot{
        .load = 0.96f, .waited = 0.25f, .frame_rate = 0.9f, .behind = true};
    const ResolutionPolicy::WindowMetrics cool{
        .load = 0.30f, .waited = 0.0f, .frame_rate = 1.0f, .behind = false};

    // 1. Overload for OVERLOADED_WINDOWS (3) lowers reduction 0 -> 1 and flips GPU model on after 2.
    u32 reduction = 0;
    bool model_costs = false;
    for (u32 i = 0; i < T::OVERLOADED_WINDOWS - 1; ++i) {
        const auto d = policy.EvaluateWindow(hot, asked, reduction, true, true, model_costs, 1.0);
        CHECK(d.scale_action == ResolutionPolicy::ScaleAction::None);
        model_costs = d.model_costs_frames;
    }
    CHECK(model_costs); // flipped after MODEL_CHANGE_WINDOWS (2)
    const auto drop = policy.EvaluateWindow(hot, asked, reduction, true, true, model_costs, 1.0);
    CHECK(drop.scale_action == ResolutionPolicy::ScaleAction::Lowered);
    CHECK(drop.reduction == 1);
    reduction = drop.reduction;

    // 2. Settling windows ignore load before roomy windows count toward raise.
    for (u32 i = 0; i < T::SETTLING_WINDOWS; ++i) {
        const auto d = policy.EvaluateWindow(cool, asked, reduction, true, true, model_costs, 1.0);
        CHECK(d.scale_action == ResolutionPolicy::ScaleAction::None);
    }
    for (u32 i = 0; i < T::ROOMY_WINDOWS - 1; ++i) {
        const auto d = policy.EvaluateWindow(cool, asked, reduction, true, true, model_costs, 1.0);
        CHECK(d.scale_action == ResolutionPolicy::ScaleAction::None);
    }
    const auto raised = policy.EvaluateWindow(cool, asked, reduction, true, true, model_costs, 1.0);
    CHECK(raised.scale_action == ResolutionPolicy::ScaleAction::RaisedRoom);
    CHECK(raised.reduction == 0);
    reduction = raised.reduction;

    // 3. Failing immediately after an unproven raise doubles raise_patience (60 -> 120).
    for (u32 i = 0; i < T::SETTLING_WINDOWS; ++i) {
        (void)policy.EvaluateWindow(hot, asked, reduction, true, false, false, 1.0);
    }
    for (u32 i = 0; i < T::OVERLOADED_WINDOWS; ++i) {
        const auto d = policy.EvaluateWindow(hot, asked, reduction, true, false, false, 1.0);
        reduction = d.reduction;
    }
    CHECK(reduction == 1);
    CHECK(policy.RaisePatience() == T::CALM_WINDOWS * 2);
}

TEST_CASE("DownscaledTargetPolicy: half-scale X/XY, stride-safe full-size use, per-viewport split",
          "[video_core]") {
    using namespace VideoCore;
    DownscaledTargetPolicy policy;

    auto make_params = [](PAddr addr, u32 w, u32 h, u32 stride) {
        SurfaceParams p{};
        p.addr = addr;
        p.width = w;
        p.height = h;
        p.stride = stride;
        p.is_tiled = true;
        p.pixel_format = PixelFormat::RGBA8;
        p.UpdateParams();
        return p;
    };

    const auto buf = make_params(0x18000000, 480, 400, 480);
    const Common::Rectangle<u32> full_vp{0, 400, 480, 0};
    const Common::Rectangle<u32> small_vp{0, 320, 240, 0};

    // 1. Half-X display transfer marks target half_x only.
    CHECK(policy.NoteDisplayTransferSource(buf, /*half_x=*/true, /*half_y=*/false));
    const auto d1 = policy.EvaluateScale(buf, full_vp);
    CHECK(d1.found);
    CHECK(d1.half_x);
    CHECK_FALSE(d1.half_y);

    // 2. Full-size use with a DIFFERENT stride (Luigi's Mansion) does NOT invalidate half-scale!
    const auto diff_stride = make_params(0x18000000, 240, 320, 240);
    CHECK_FALSE(policy.NoteFullSizeUse(diff_stride));

    // 3. Full-size use with the SAME stride invalidates half-scale for small_vp while preserving
    // full_vp's recorded half-scale outcome (Majora's Mask split-screen).
    (void)policy.EvaluateScale(buf, small_vp);
    CHECK(policy.NoteFullSizeUse(buf));
    const auto d_small = policy.EvaluateScale(buf, small_vp);
    CHECK(d_small.found);
    CHECK_FALSE(d_small.half_x);
    CHECK_FALSE(d_small.half_y);
}

TEST_CASE("LateReadbackPolicy: pixel cap, streak promotion, gap reset, and once-only notify",
          "[video_core]") {
    using namespace VideoCore;
    using T = LateReadbackPolicy::Thresholds;
    LateReadbackPolicy policy;

    CHECK(LateReadbackPolicy::IsEligible(16, 16, 1));
    CHECK_FALSE(LateReadbackPolicy::IsEligible(32, 32, 1));
    CHECK_FALSE(LateReadbackPolicy::IsEligible(8, 8, 2));
    CHECK(LateReadbackPolicy::CoversRead(128, 256, 128, 256));
    CHECK(LateReadbackPolicy::CoversRead(128, 256, 380, 4));
    CHECK_FALSE(LateReadbackPolicy::CoversRead(128, 256, 0, 4096));
    CHECK_FALSE(LateReadbackPolicy::CoversRead(128, 256, 381, 4));
    CHECK_FALSE(LateReadbackPolicy::TouchesRows(64, 64, 0, 64, 128, 3));
    CHECK(LateReadbackPolicy::TouchesRows(64, 65, 0, 64, 128, 3));
    CHECK(LateReadbackPolicy::TouchesRows(319, 8, 0, 64, 128, 3));
    CHECK_FALSE(LateReadbackPolicy::TouchesRows(320, 8, 0, 64, 128, 3));

    constexpr PAddr ADDR = 0x18050000;
    constexpr u32 SIZE = 1024;

    // Reads with a gap > LATE_FRAME_GAP reset streak instead of promoting.
    CHECK_FALSE(policy.NoteRead(ADDR, SIZE, 1).promoted);
    CHECK_FALSE(policy.NoteRead(ADDR, SIZE, 10).promoted);

    // Build LATE_STREAK (8) consecutive recurring frames -> promotes on frame 8!
    for (u64 f = 11; f < 10 + T::LATE_STREAK - 1; ++f) {
        const auto d = policy.NoteRead(ADDR, SIZE, f);
        CHECK_FALSE(d.promoted);
        CHECK_FALSE(d.newly_promoted);
    }
    const auto first_promote = policy.NoteRead(ADDR, SIZE, 10 + T::LATE_STREAK - 1);
    CHECK(first_promote.promoted);
    CHECK(first_promote.newly_promoted);

    // Subsequent reads stay promoted with newly_promoted == false.
    const auto second = policy.NoteRead(ADDR, SIZE, 10 + T::LATE_STREAK);
    CHECK(second.promoted);
    CHECK_FALSE(second.newly_promoted);

    policy.Reset();
    for (u32 i = 0; i < T::MAX_ENTRIES; ++i) {
        for (u32 frame = 1; frame <= T::LATE_STREAK; ++frame)
            (void)policy.NoteRead(ADDR + i * SIZE, SIZE, frame);
        REQUIRE(policy.EntryAt(i).late);
    }
    const auto later = T::LATE_STREAK + T::LATE_FRAME_GAP + 1;
    const PAddr next = ADDR + T::MAX_ENTRIES * SIZE;
    (void)policy.NoteRead(next, SIZE, later);
    CHECK(policy.EntryAt(0).addr == ADDR);
    policy.Retire(0);
    for (u32 frame = 0; frame < T::LATE_STREAK; ++frame)
        (void)policy.NoteRead(next, SIZE, later + frame);
    CHECK(policy.EntryAt(0).addr == next);
    CHECK(policy.EntryAt(0).late);
}

TEST_CASE("Vulkan::InPlaceData: calm trial promotion, write invalidation, and GPU wait tick",
          "[video_core]") {
    u32 watch_on = 0;
    u32 watch_off = 0;
    u32 settled = 0;
    Vulkan::InPlaceData in_place{
        [&](PAddr, u32, bool watch) { (watch ? watch_on : watch_off)++; },
        [&](PAddr, u32) { settled++; },
        /*log=*/false,
    };

    constexpr PAddr VERT_ADDR = 0x20004000; // FCRAM page
    constexpr u32 VERT_SIZE = 256;

    // 1. Fresh page enters Trial (copied for CALM_FRAMES = 30 frames), watched once.
    CHECK_FALSE(in_place.Use(VERT_ADDR, VERT_SIZE, /*tick=*/1));
    CHECK(watch_on == 1);
    for (u32 f = 1; f < 30; ++f) {
        in_place.OnFrame();
        CHECK_FALSE(in_place.Use(VERT_ADDR, VERT_SIZE, /*tick=*/1 + f));
    }

    // 2. On frame 30 it promotes to InPlace and settles once!
    in_place.OnFrame();
    CHECK(in_place.Use(VERT_ADDR, VERT_SIZE, /*tick=*/50));
    CHECK(settled == 1);
    const u64 gen_before = in_place.Generation();

    // 3. CPU write while GPU is at tick 40 (< last_use 50) returns wait tick 50, unwatches,
    // bumps generation, and forces copied mode again.
    CHECK(in_place.OnWrite(VERT_ADDR, VERT_SIZE, /*gpu_tick=*/40) == 50);
    CHECK(watch_off == 1);
    CHECK(in_place.Generation() == gen_before + 1);
    CHECK_FALSE(in_place.Use(VERT_ADDR, VERT_SIZE, /*tick=*/51));
}

TEST_CASE("Vulkan::StandIn::Configure covers Gas, LogicOp, ProcTex, OwnPixel, BlendEmul, CustomNormal",
          "[video_core]") {
    using TextureType = Pica::TexturingRegs::TextureConfig::TextureType;
    using LogicOp = Pica::FramebufferRegs::LogicOp;
    using BlendEq = Pica::FramebufferRegs::BlendEquation;
    using BlendFactor = Pica::FramebufferRegs::BlendFactor;
    using Source = Pica::TexturingRegs::TevStageConfig::Source;

    Pica::RegsInternal regs{};
    regs.lighting.disable.Assign(1);
    regs.framebuffer.output_merger.alphablend_enable.Assign(1);
    regs.texturing.tev_stage0.color_op.Assign(Pica::TexturingRegs::TevStageConfig::Operation::Replace);
    regs.texturing.tev_stage0.color_source1.Assign(Source::PrimaryColor);

    const auto make_fs = [&] {
        Pica::Shader::FSConfig fs{regs};
        fs.framebuffer.depth_from_viewport.Assign(1);
        return fs;
    };

    Vulkan::StandInConfig cfg{};
    u32 variant = 0;
    Pica::Shader::UserConfig user{};

    SECTION("Plain unlit + Gas fog + LogicOp emulation stay in hot plain variants") {
        auto fs = make_fs();
        fs.texture.fog_mode.Assign(Pica::TexturingRegs::FogMode::Gas);
        fs.framebuffer.logic_op.Assign(LogicOp::CopyInverted);
        REQUIRE(Vulkan::StandInConfigure(fs, user, TextureType::Texture2D, 2, cfg, variant));
        CHECK(variant == Vulkan::STAND_IN_LIT_VARIANTS);
        CHECK(cfg.frame.w == 3);
        CHECK(cfg.stage_count.y == 2);
        CHECK(cfg.stage_count.z == 3);
        CHECK(Vulkan::StandInShadingRateOf(Vulkan::StandInShaderId(variant, 2)) == 2);
    }

    SECTION("ProcTex selects dedicated unlit/lit ProcTex variants with coarse shading") {
        auto pt_regs = regs;
        pt_regs.texturing.tev_stage0.color_source1.Assign(Source::Texture3);
        Pica::Shader::FSConfig fs{pt_regs};
        fs.framebuffer.depth_from_viewport.Assign(1);
        fs.proctex.enable.Assign(1);
        fs.proctex.lut_width = 128;
        fs.proctex.noise_enable.Assign(1);
        fs.proctex.separate_alpha.Assign(1);
        REQUIRE(Vulkan::StandInConfigure(fs, user, TextureType::Texture2D, 2, cfg, variant));
        CHECK(variant == Vulkan::STAND_IN_PROCTEX_UNLIT_VARIANT);
        CHECK((cfg.proctex_0.x & 1) == 1);
        CHECK((cfg.proctex_0.x & 8) == 8);
        CHECK((cfg.proctex_0.x & 16) == 16);
        CHECK(cfg.proctex_0.w == 128);
        CHECK(cfg.stage_count.y == 2);

        fs.lighting.enable.Assign(1);
        REQUIRE(Vulkan::StandInConfigure(fs, user, TextureType::Shadow2D, 2, cfg, variant));
        CHECK(variant == Vulkan::STAND_IN_PROCTEX_LIT_BASE + 1);
        CHECK(Vulkan::StandInShadingRateOf(Vulkan::StandInShaderId(variant, 2)) == 2);

        // Shadow target with ProcTex also covered (at forced 1x1 rate).
        fs.framebuffer.shadow_rendering.Assign(1);
        REQUIRE(Vulkan::StandInConfigure(fs, user, TextureType::Texture2D, 2, cfg, variant));
        CHECK(variant == Vulkan::STAND_IN_SHADOW_BASE);
        CHECK(cfg.stage_count.y == 0);
        CHECK(Vulkan::StandInShadingRateOf(Vulkan::StandInShaderId(variant, 2)) == 0);
    }

    SECTION("OwnPixel and BlendEmul select fast unlit vs full variants and force 1x1 rate") {
        auto fs = make_fs();
        fs.texture.own_pixel.Assign(1);
        REQUIRE(Vulkan::StandInConfigure(fs, user, TextureType::Texture2D, 2, cfg, variant));
        CHECK(variant == Vulkan::STAND_IN_OWN_PIXEL_FAST_VARIANT);
        CHECK(cfg.stage_count.w == 1);
        CHECK(cfg.stage_count.y == 0);
        CHECK(Vulkan::StandInShadingRateOf(Vulkan::StandInShaderId(variant, 2)) == 0);

        fs.lighting.enable.Assign(1);
        REQUIRE(Vulkan::StandInConfigure(fs, user, TextureType::Texture2D, 2, cfg, variant));
        CHECK(variant == Vulkan::STAND_IN_OWN_PIXEL_FULL_VARIANT);
        CHECK(cfg.stage_count.y == 0);

        auto fs_blend = make_fs();
        fs_blend.framebuffer.requested_rgb_blend.eq = BlendEq::Min;
        fs_blend.framebuffer.requested_rgb_blend.src_factor = BlendFactor::SourceAlpha;
        fs_blend.framebuffer.requested_rgb_blend.dst_factor = BlendFactor::One;
        REQUIRE(Vulkan::StandInConfigure(fs_blend, user, TextureType::Texture2D, 2, cfg, variant));
        CHECK(variant == Vulkan::STAND_IN_BLEND_FAST_VARIANT);
        CHECK(cfg.blend.x == 1);
        CHECK((cfg.blend.y & 255) == static_cast<s32>(BlendFactor::SourceAlpha));
        CHECK((cfg.blend.y >> 8) == static_cast<s32>(BlendFactor::One));
        CHECK(cfg.stage_count.y == 0);
        CHECK(Vulkan::StandInShadingRateOf(Vulkan::StandInShaderId(variant, 2)) == 0);
    }

    SECTION("CustomNormal and ShadowCube refusal") {
        auto fs = make_fs();
        fs.lighting.enable.Assign(1);
        user.use_custom_normal.Assign(1);
        REQUIRE(Vulkan::StandInConfigure(fs, user, TextureType::Texture2D, 2, cfg, variant));
        CHECK(variant == Vulkan::STAND_IN_CUSTOM_NORMAL_VARIANT);
        CHECK(cfg.lighting.y == 3);
        CHECK(cfg.stage_count.y == 2);

        user.raw = 0;
        CHECK_FALSE(Vulkan::StandInConfigure(fs, user, TextureType::ShadowCube, 2, cfg, variant));
        CHECK(Vulkan::StandInWhyNotKnown(fs, user, TextureType::ShadowCube) != nullptr);
    }
}

TEST_CASE("SPIRV::GenerateVertexShader emits valid SPIR-V 1.3 across all PICA VS ops and control flow",
          "[video_core]") {
    using namespace Pica::Shader::Generator;
    using nihstro::Instruction;
    using nihstro::OpCode;

    const auto make_swizzle = [](u32 dest_mask, u32 s1x = 0, u32 s1y = 1, u32 s1z = 2, u32 s1w = 3,
                                 bool neg1 = false, u32 s2x = 0, u32 s2y = 1, u32 s2z = 2,
                                 u32 s2w = 3, bool neg2 = false, u32 s3x = 0, u32 s3y = 1,
                                 u32 s3z = 2, u32 s3w = 3, bool neg3 = false) -> u32 {
        const u32 s1 = (s1x << 6) | (s1y << 4) | (s1z << 2) | s1w;
        const u32 s2 = (s2x << 6) | (s2y << 4) | (s2z << 2) | s2w;
        const u32 s3 = (s3x << 6) | (s3y << 4) | (s3z << 2) | s3w;
        return (dest_mask & 0xFu) | (neg1 ? (1u << 4) : 0u) | (s1 << 5) |
               (neg2 ? (1u << 13) : 0u) | (s2 << 14) | (neg3 ? (1u << 22) : 0u) | (s3 << 23);
    };

    const auto arith = [](OpCode::Id op, u32 dest, u32 src1, u32 src2, u32 swz, u32 addr = 0) -> u32 {
        Instruction ins{};
        ins.opcode.Assign(op);
        ins.common.dest.Assign(dest);
        ins.common.src1.Assign(src1);
        ins.common.src2.Assign(src2);
        ins.common.operand_desc_id.Assign(swz);
        ins.common.address_register_index.Assign(addr);
        return ins.hex;
    };

    const auto mad_op = [](OpCode::Id op, u32 dest, u32 src1, u32 src2, u32 src3, u32 swz,
                           u32 addr = 0) -> u32 {
        Instruction ins{};
        ins.opcode.Assign(op);
        ins.mad.dest.Assign(dest);
        ins.mad.src1.Assign(src1);
        ins.mad.src2.Assign(src2);
        ins.mad.src3.Assign(src3);
        ins.mad.operand_desc_id.Assign(swz);
        ins.mad.address_register_index.Assign(addr);
        return ins.hex;
    };

    const auto flow = [](OpCode::Id op, u32 dest, u32 num, u32 uniform_id = 0,
                         Instruction::FlowControlType::Op cop =
                             Instruction::FlowControlType::Op::JustX,
                         u32 refx = 1, u32 refy = 1) -> u32 {
        Instruction ins{};
        ins.opcode.Assign(op);
        ins.flow_control.dest_offset.Assign(dest);
        ins.flow_control.num_instructions.Assign(num);
        ins.flow_control.bool_uniform_id.Assign(uniform_id);
        ins.flow_control.op.Assign(cop);
        ins.flow_control.refx.Assign(refx);
        ins.flow_control.refy.Assign(refy);
        return ins.hex;
    };

    const auto check_spv = [](const char* tag, const Pica::ShaderSetup& setup,
                              const PicaVSConfig& cfg, const ExtraVSConfig& extra) {
        const auto spv = SPIRV::GenerateVertexShader(setup, cfg, extra);
        REQUIRE(spv.size() >= 10);
        CHECK(spv[0] == 0x07230203u); // SPIR-V magic
        CHECK(spv[1] == 0x00010300u); // SPIR-V 1.3
        if (const char* dump_dir = std::getenv("AZAHAR_DUMP_TEST_SPV"); dump_dir && *dump_dir) {
            const std::string spv_path = std::string(dump_dir) + "/" + tag + ".spv";
            std::ofstream out(spv_path, std::ios::binary);
            out.write(reinterpret_cast<const char*>(spv.data()),
                      static_cast<std::streamsize>(spv.size() * sizeof(u32)));
            const std::string glsl = GLSL::GenerateVertexShader(setup, cfg, extra);
            if (!glsl.empty()) {
                const std::string glsl_path = std::string(dump_dir) + "/" + tag + ".vert";
                std::ofstream gout(glsl_path);
                gout << "#version 450\n#define VULKAN 1\n" << glsl;
            }
        }
        return spv;
    };

    const auto make_base_config = [](Pica::RegsInternal& regs, Pica::ShaderSetup& setup,
                                     bool wide = false) {
        regs.rasterizer.vs_output_total.Assign(3);
        regs.vs.output_mask.Assign(0x7);
        regs.rasterizer.vs_output_attributes[0].map_x.Assign(
            Pica::RasterizerRegs::VSOutputAttributes::POSITION_X);
        regs.rasterizer.vs_output_attributes[0].map_y.Assign(
            Pica::RasterizerRegs::VSOutputAttributes::POSITION_Y);
        regs.rasterizer.vs_output_attributes[0].map_z.Assign(
            Pica::RasterizerRegs::VSOutputAttributes::POSITION_Z);
        regs.rasterizer.vs_output_attributes[0].map_w.Assign(
            Pica::RasterizerRegs::VSOutputAttributes::POSITION_W);
        regs.rasterizer.vs_output_attributes[1].map_x.Assign(
            Pica::RasterizerRegs::VSOutputAttributes::COLOR_R);
        regs.rasterizer.vs_output_attributes[1].map_y.Assign(
            Pica::RasterizerRegs::VSOutputAttributes::COLOR_G);
        regs.rasterizer.vs_output_attributes[1].map_z.Assign(
            Pica::RasterizerRegs::VSOutputAttributes::COLOR_B);
        regs.rasterizer.vs_output_attributes[1].map_w.Assign(
            Pica::RasterizerRegs::VSOutputAttributes::COLOR_A);
        regs.rasterizer.vs_output_attributes[2].map_x.Assign(
            Pica::RasterizerRegs::VSOutputAttributes::TEXCOORD0_U);
        regs.rasterizer.vs_output_attributes[2].map_y.Assign(
            Pica::RasterizerRegs::VSOutputAttributes::TEXCOORD0_V);
        PicaVSConfig cfg{regs, setup};
        cfg.state.wide_top_screen = wide ? 1 : 0;
        return cfg;
    };

    const auto make_extra = [](bool sanitize_mul, bool use_gs, bool clip_planes) {
        ExtraVSConfig extra{};
        extra.use_clip_planes = clip_planes ? 1 : 0;
        extra.use_geometry_shader = use_gs ? 1 : 0;
        extra.sanitize_mul = sanitize_mul ? 1 : 0;
        extra.separable_shader = 1;
        extra.load_flags.fill(AttribLoadFlags::Float);
        extra.load_flags[1] = AttribLoadFlags::Sint | AttribLoadFlags::ZeroW;
        extra.load_flags[2] = AttribLoadFlags::Uint;
        return extra;
    };

    SECTION("Full arithmetic, swizzles, partial masks, sanitize_mul, wide, clip, GS passthrough") {
        Pica::RegsInternal regs{};
        Pica::ShaderSetup setup{};
        Pica::SwizzleData swz{};
        swz[0] = make_swizzle(0xF);                                // xyzw, identity
        swz[1] = make_swizzle(0x8, 3, 2, 1, 0, true);              // .x only, negated wzyx
        swz[2] = make_swizzle(0xE, 0, 1, 2, 3, false, 1, 1, 1, 1); // .xyz (3 comps)
        swz[3] = make_swizzle(0x3, 0, 1, 2, 3, false, 0, 1, 2, 3, true); // .zw (2 comps)
        setup.UpdateSwizzleData(swz, 4);

        Pica::ProgramCode code{};
        u32 pc = 0;
        code[pc++] = arith(OpCode::Id::MOV, 0x10, 0x00, 0x00, 0);          // r0 = v0
        code[pc++] = arith(OpCode::Id::ADD, 0x11, 0x01, 0x20, 0);          // r1 = v1 + c0
        code[pc++] = arith(OpCode::Id::MUL, 0x12, 0x10, 0x11, 0);          // r2 = r0 * r1
        code[pc++] = arith(OpCode::Id::FLR, 0x12, 0x12, 0x00, 2);          // r2.xyz = floor(r2)
        code[pc++] = arith(OpCode::Id::MAX, 0x12, 0x12, 0x02, 3);          // r2.zw = max(r2, -v2)
        code[pc++] = arith(OpCode::Id::MIN, 0x12, 0x12, 0x21, 0);          // r2 = min(r2, c1)
        code[pc++] = arith(OpCode::Id::DP3, 0x13, 0x10, 0x22, 1);          // r3.x = dp3
        code[pc++] = arith(OpCode::Id::DP4, 0x13, 0x10, 0x23, 2);          // r3.xyz = dp4
        code[pc++] = arith(OpCode::Id::DPH, 0x13, 0x10, 0x24, 3);          // r3.zw = dph
        code[pc++] = arith(OpCode::Id::RCP, 0x14, 0x13, 0x00, 1);          // r4.x = 1/r3.x
        code[pc++] = arith(OpCode::Id::RSQ, 0x14, 0x13, 0x00, 2);          // r4.xyz = rsq
        code[pc++] = arith(OpCode::Id::EX2, 0x15, 0x14, 0x00, 1);          // r5.x = exp2
        code[pc++] = arith(OpCode::Id::LG2, 0x15, 0x15, 0x00, 3);          // r5.zw = log2
        code[pc++] = arith(OpCode::Id::SGE, 0x16, 0x10, 0x11, 0);          // r6 = sge
        code[pc++] = arith(OpCode::Id::SLT, 0x16, 0x16, 0x12, 2);          // r6.xyz = slt
        code[pc++] = mad_op(OpCode::Id::MAD, 0x00, 0x10, 0x11, 0x25, 0);   // o0 = r0*r1 + c5
        code[pc++] = mad_op(OpCode::Id::MADI, 0x01, 0x12, 0x26, 0x16, 2);  // o1.xyz = mad inv
        code[pc++] = arith(OpCode::Id::MOV, 0x02, 0x15, 0x00, 3);          // o2.zw = r5
        code[pc++] = flow(OpCode::Id::END, 0, 0);
        setup.UpdateProgramCode(code, pc);

        const auto cfg = make_base_config(regs, setup, true);
        check_spv("vs_arith_fast", setup, cfg, make_extra(false, false, true));
        check_spv("vs_arith_sane", setup, cfg, make_extra(true, false, true));
        check_spv("vs_arith_gs", setup, cfg, make_extra(false, true, false));
        for (const bool sanitize : {false, true}) {
            auto extra = make_extra(sanitize, false, false);
            const auto fast = MathOps(SPIRV::GenerateVertexShader(setup, cfg, extra));
            extra.precise_math = 1;
            const auto ordered = MathOps(check_spv(sanitize ? "vs_precise_sane" : "vs_precise",
                                                   setup, cfg, extra));
            CHECK(fast.first == ordered.first + 3); // DP3, DP4 and DPH
            CHECK(ordered.second >= fast.second + 8); // 2 + 3 + 3 ordered adds
        }
    }

    SECTION("MOVA, relative uniform addressing, LOOP, CMP, IFC/IFU, CALL, forward & backward JMP") {
        Pica::RegsInternal regs{};
        Pica::ShaderSetup setup{};
        Pica::SwizzleData swz{};
        swz[0] = make_swizzle(0xF);
        swz[1] = make_swizzle(0xC); // .xy for MOVA
        setup.UpdateSwizzleData(swz, 2);

        // Program 1: MOVA + LOOP + CMP + IFC/IFU + CALL + forward JMP (straight_jumps = true)
        Pica::ProgramCode code{};
        u32 pc = 0;
        code[pc++] = arith(OpCode::Id::MOVA, 0x00, 0x00, 0x00, 1); // addr.xy = ivec2(v0)
        code[pc++] = arith(OpCode::Id::MOV, 0x10, 0x20, 0x00, 0, 1); // r0 = c[0 + a0.x]
        code[pc++] = arith(OpCode::Id::ADD, 0x10, 0x10, 0x21, 0, 2); // r0 += c[1 + a0.y]
        // LOOP i0 from pc+1 (4) to dest_offset (5) inclusive
        code[pc++] = flow(OpCode::Id::LOOP, 5, 0, 0);
        code[pc++] = arith(OpCode::Id::ADD, 0x10, 0x10, 0x22, 0, 3); // r0 += c[2 + aL]
        code[pc++] = arith(OpCode::Id::NOP, 0, 0, 0, 0);
        // CMP with different x/y ops
        {
            Instruction cmp{};
            cmp.opcode.Assign(OpCode::Id::CMP);
            cmp.common.src1.Assign(0x10);
            cmp.common.src2.Assign(0x23);
            cmp.common.operand_desc_id.Assign(0);
            cmp.common.compare_op.x.Assign(Instruction::Common::CompareOpType::Op::LessThan);
            cmp.common.compare_op.y.Assign(Instruction::Common::CompareOpType::Op::GreaterEqual);
            code[pc++] = cmp.hex;
        }
        // IFC (pc=7): if=[8..9), else=[9..10)
        code[pc++] = flow(OpCode::Id::IFC, 9, 1, 0, Instruction::FlowControlType::Op::And, 1, 0);
        code[pc++] = arith(OpCode::Id::ADD, 0x10, 0x10, 0x24, 0); // pc=8
        code[pc++] = arith(OpCode::Id::MUL, 0x10, 0x10, 0x25, 0); // pc=9
        // CALLU b1 -> sub at [15..17)
        code[pc++] = flow(OpCode::Id::CALLU, 15, 2, 1); // pc=10
        // Forward JMPC -> pc=13
        code[pc++] = flow(OpCode::Id::JMPC, 13, 0, 0, Instruction::FlowControlType::Op::JustX, 1, 1);
        code[pc++] = arith(OpCode::Id::ADD, 0x10, 0x10, 0x26, 0); // pc=12
        code[pc++] = arith(OpCode::Id::MOV, 0x00, 0x10, 0x00, 0); // pc=13
        code[pc++] = flow(OpCode::Id::END, 0, 0);                 // pc=14
        // Subroutine [15..17)
        code[pc++] = arith(OpCode::Id::ADD, 0x10, 0x10, 0x27, 0); // pc=15
        code[pc++] = arith(OpCode::Id::MOV, 0x01, 0x10, 0x00, 0); // pc=16
        setup.UpdateProgramCode(code, pc);

        auto cfg = make_base_config(regs, setup, false);
        check_spv("vs_flow_forward", setup, cfg, make_extra(false, false, true));
        // Also test bool specialization resolving CALLU
        cfg.state.bool_uniform_mask = 0x2;
        cfg.state.bool_uniform_values = 0x2;
        check_spv("vs_flow_spec", setup, cfg, make_extra(true, false, false));

        // Program 2: Backward jump (straight_jumps = false -> OpSwitch inside loop)
        Pica::ProgramCode back_code{};
        u32 bpc = 0;
        back_code[bpc++] = arith(OpCode::Id::MOV, 0x10, 0x00, 0x00, 0); // pc=0
        // pc=1: loop target
        back_code[bpc++] = arith(OpCode::Id::ADD, 0x10, 0x10, 0x20, 0); // pc=1
        back_code[bpc++] = flow(OpCode::Id::JMPU, 1, 0, 0);             // pc=2: if b0 jump back to 1
        back_code[bpc++] = arith(OpCode::Id::MOV, 0x00, 0x10, 0x00, 0); // pc=3
        back_code[bpc++] = flow(OpCode::Id::END, 0, 0);                 // pc=4
        Pica::ShaderSetup back_setup{};
        back_setup.UpdateSwizzleData(swz, 2);
        back_setup.UpdateProgramCode(back_code, bpc);
        const auto back_cfg = make_base_config(regs, back_setup, false);
        check_spv("vs_flow_backward", back_setup, back_cfg, make_extra(false, false, false));

        // Program 3: Non-ending program cleanly returns empty vector
        Pica::ProgramCode bad_code{};
        bad_code[0] = arith(OpCode::Id::MOV, 0x00, 0x00, 0x00, 0);
        Pica::ShaderSetup bad_setup{};
        bad_setup.UpdateSwizzleData(swz, 2);
        bad_setup.UpdateProgramCode(bad_code, 1);
        const auto bad_cfg = make_base_config(regs, bad_setup, false);
        CHECK(SPIRV::GenerateVertexShader(bad_setup, bad_cfg, make_extra(false, false, false))
                  .empty());
    }

    SECTION("TrivialVertexShader (narrow/wide, clip on/off) and FixedGeometryShader (clip on/off)") {
        const auto check_blob = [](const char* tag, const std::vector<u32>& spv,
                                   const std::string& glsl, const char* ext) {
            REQUIRE(spv.size() >= 10);
            CHECK(spv[0] == 0x07230203u); // SPIR-V magic
            CHECK(spv[1] == 0x00010300u); // SPIR-V 1.3
            if (const char* dump_dir = std::getenv("AZAHAR_DUMP_TEST_SPV");
                dump_dir && *dump_dir) {
                const std::string spv_path = std::string(dump_dir) + "/" + tag + ".spv";
                std::ofstream out(spv_path, std::ios::binary);
                out.write(reinterpret_cast<const char*>(spv.data()),
                          static_cast<std::streamsize>(spv.size() * sizeof(u32)));
                if (!glsl.empty()) {
                    const std::string glsl_path = std::string(dump_dir) + "/" + tag + ext;
                    std::ofstream gout(glsl_path);
                    gout << "#version 450\n#define VULKAN 1\n" << glsl;
                }
            }
        };

        check_blob("vs_trivial_narrow_clip", SPIRV::GenerateTrivialVertexShader(true, false),
                   GLSL::GenerateTrivialVertexShader(true, true, false), ".vert");
        check_blob("vs_trivial_wide_clip", SPIRV::GenerateTrivialVertexShader(true, true),
                   GLSL::GenerateTrivialVertexShader(true, true, true), ".vert");
        check_blob("vs_trivial_narrow_noclip", SPIRV::GenerateTrivialVertexShader(false, false),
                   GLSL::GenerateTrivialVertexShader(false, true, false), ".vert");

        Pica::RegsInternal gs_regs{};
        Pica::ShaderSetup gs_setup{};
        make_base_config(gs_regs, gs_setup, false);
        gs_regs.rasterizer.vs_output_total.Assign(4);
        gs_regs.vs.output_mask.Assign(0xF);
        gs_regs.rasterizer.vs_output_attributes[3].map_x.Assign(
            Pica::RasterizerRegs::VSOutputAttributes::QUATERNION_X);
        gs_regs.rasterizer.vs_output_attributes[3].map_y.Assign(
            Pica::RasterizerRegs::VSOutputAttributes::QUATERNION_Y);
        gs_regs.rasterizer.vs_output_attributes[3].map_z.Assign(
            Pica::RasterizerRegs::VSOutputAttributes::QUATERNION_Z);
        gs_regs.rasterizer.vs_output_attributes[3].map_w.Assign(
            Pica::RasterizerRegs::VSOutputAttributes::QUATERNION_W);
        const PicaFixedGSConfig gs_cfg{gs_regs};
        const ExtraFixedGSConfig gs_clip{1, 1};
        const ExtraFixedGSConfig gs_noclip{0, 1};

        check_blob("gs_fixed_clip", SPIRV::GenerateFixedGeometryShader(gs_cfg, gs_clip),
                   GLSL::GenerateFixedGeometryShader(gs_cfg, gs_clip), ".geom");
        check_blob("gs_fixed_noclip", SPIRV::GenerateFixedGeometryShader(gs_cfg, gs_noclip),
                   GLSL::GenerateFixedGeometryShader(gs_cfg, gs_noclip), ".geom");
    }
}

TEST_CASE("BlurTapDetector recognizes vertex- and UV-shifted multi-draw taps and enforces guards",
          "[video_core]") {
    using Detector = VideoCore::BlurTapDetector;
    using TapDraw = Detector::TapDraw;
    Detector detector;

    const auto make_flipped_quad = [](f32 dx, f32 dy, PAddr src = 0x18400100,
                                      PAddr dst = 0x18404180, u32 size = 64) {
        const f32 s = static_cast<f32>(size);
        return TapDraw{
            .dst_addr = dst,
            .dst_width = size,
            .dst_height = size,
            .src_addr = src,
            .src_width = size,
            .src_height = size,
            .src_format = 0,
            .vp_width = s,
            .vp_height = s,
            .count = 4,
            .px = {s + dx, dx, s + dx, dx, 0.f, 0.f},
            .py = {dy, dy, s + dy, s + dy, 0.f, 0.f},
            .tx = {0.f, s, 0.f, s, 0.f, 0.f},
            .ty = {s, s, 0.f, 0.f, 0.f, 0.f},
        };
    };

    SECTION("Vertex-shifted 8-tap bloom ring (Stella Glow pattern)") {
        const std::array<std::pair<f32, f32>, 8> offsets = {{
            {-1.25f, -1.25f},
            {-1.25f, +1.25f},
            {+1.25f, +1.25f},
            {+1.25f, -1.25f},
            {0.f, +1.25f},
            {0.f, -1.25f},
            {+1.25f, 0.f},
            {-1.25f, 0.f},
        }};
        REQUIRE_FALSE(detector.NoteDraw(make_flipped_quad(offsets[0].first, offsets[0].second)));
        for (std::size_t i = 1; i < offsets.size(); ++i) {
            CHECK(detector.NoteDraw(make_flipped_quad(offsets[i].first, offsets[i].second)));
        }
    }

    SECTION("UV-shifted upright taps match identically") {
        const auto make_uv_quad = [](f32 du, f32 dv) {
            return TapDraw{
                .dst_addr = 0x18404180,
                .dst_width = 64,
                .dst_height = 64,
                .src_addr = 0x18400100,
                .src_width = 64,
                .src_height = 64,
                .src_format = 0,
                .vp_width = 64.f,
                .vp_height = 64.f,
                .count = 4,
                .px = {0.f, 64.f, 0.f, 64.f, 0.f, 0.f},
                .py = {0.f, 0.f, 64.f, 64.f, 0.f, 0.f},
                .tx = {du, 64.f + du, du, 64.f + du, 0.f, 0.f},
                .ty = {dv, dv, 64.f + dv, 64.f + dv, 0.f, 0.f},
            };
        };
        REQUIRE_FALSE(detector.NoteDraw(make_uv_quad(0.f, 0.f)));
        CHECK(detector.NoteDraw(make_uv_quad(1.f, 0.f)));
        CHECK(detector.NoteDraw(make_uv_quad(2.f, 0.f)));
    }

    SECTION("Rejects screen-sized targets, tiny sprites, scaled draws, and out-of-range steps") {
        // Screen-sized target (240x320 > MAX_BLUR_PIXELS)
        TapDraw screen = make_flipped_quad(0.f, 0.f);
        screen.dst_width = 240;
        screen.dst_height = 320;
        REQUIRE_FALSE(detector.NoteDraw(screen));
        screen = make_flipped_quad(1.f, 0.f);
        screen.dst_width = 240;
        screen.dst_height = 320;
        CHECK_FALSE(detector.NoteDraw(screen));

        // Tiny 16x16 sprite inside 64x64 viewport (< 50% coverage)
        const auto make_sprite = [](f32 dx) {
            return TapDraw{
                .dst_addr = 0x18404180,
                .dst_width = 64,
                .dst_height = 64,
                .src_addr = 0x18400100,
                .src_width = 64,
                .src_height = 64,
                .src_format = 0,
                .vp_width = 64.f,
                .vp_height = 64.f,
                .count = 4,
                .px = {dx, dx + 16.f, dx, dx + 16.f, 0.f, 0.f},
                .py = {0.f, 0.f, 16.f, 16.f, 0.f, 0.f},
                .tx = {0.f, 16.f, 0.f, 16.f, 0.f, 0.f},
                .ty = {0.f, 0.f, 16.f, 16.f, 0.f, 0.f},
            };
        };
        REQUIRE_FALSE(detector.NoteDraw(make_sprite(0.f)));
        CHECK_FALSE(detector.NoteDraw(make_sprite(1.f)));

        // Non-1:1 downsampling quad (2x texels per pixel)
        TapDraw scaled = make_flipped_quad(0.f, 0.f);
        for (f32& v : scaled.tx) {
            v *= 2.f;
        }
        REQUIRE_FALSE(detector.NoteDraw(scaled));
        TapDraw scaled2 = make_flipped_quad(1.f, 0.f);
        for (f32& v : scaled2.tx) {
            v *= 2.f;
        }
        CHECK_FALSE(detector.NoteDraw(scaled2));

        // Zero shift and oversized shift (> MOST_TEXEL_STEP)
        REQUIRE_FALSE(detector.NoteDraw(make_flipped_quad(0.f, 0.f)));
        CHECK_FALSE(detector.NoteDraw(make_flipped_quad(0.f, 0.f)));
        CHECK_FALSE(detector.NoteDraw(make_flipped_quad(8.f, 0.f)));

        // Reset clears streak
        REQUIRE_FALSE(detector.NoteDraw(make_flipped_quad(0.f, 0.f)));
        detector.Reset();
        CHECK_FALSE(detector.NoteDraw(make_flipped_quad(1.f, 0.f)));
    }
}

TEST_CASE("BlurTargetPolicy tracks native-scale blur buffers, depth opt-out, expiry, LRU, and reset",
          "[video_core]") {
    using Policy = VideoCore::BlurTargetPolicy;
    using T = Policy::Thresholds;
    Policy policy;

    const PAddr src = 0x18400100;
    const PAddr dst = 0x18404180;

    SECTION("Records pair, refreshes without re-adding, and expires after BUFFER_MEMORY_VBLANKS") {
        const auto first = policy.NoteBlurPair(src, 64, 64, dst, 64, 64, 10);
        CHECK(first.src_added);
        CHECK(first.dst_added);
        CHECK(policy.Count() == 2);

        const auto again = policy.NoteBlurPair(src, 64, 64, dst, 64, 64, 11);
        CHECK_FALSE(again.src_added);
        CHECK_FALSE(again.dst_added);

        CHECK(policy.IsNativeBlurTarget(src, 64, 64, 11));
        CHECK(policy.IsNativeBlurTarget(dst, 64, 64, 11 + T::BUFFER_MEMORY_VBLANKS));
        CHECK_FALSE(policy.IsNativeBlurTarget(dst, 64, 64, 11 + T::BUFFER_MEMORY_VBLANKS + 1));
    }

    SECTION("Depth use permanently opts that buffer out without affecting its partner") {
        (void)policy.NoteBlurPair(src, 64, 64, dst, 64, 64, 20);
        CHECK(policy.EvaluateFramebuffer(src, 64, 64, false, 20));
        CHECK_FALSE(policy.EvaluateFramebuffer(src, 64, 64, true, 20));
        CHECK_FALSE(policy.IsNativeBlurTarget(src, 64, 64, 20));
        CHECK(policy.EvaluateFramebuffer(dst, 64, 64, false, 20));
        CHECK(policy.IsNativeBlurTarget(dst, 64, 64, 20));
    }

    SECTION("Rejects oversized buffers, evicts LRU at cap, and Reset clears all state") {
        const auto big = policy.NoteBlurPair(0x18000000, 256, 512, dst, 64, 64, 1);
        CHECK_FALSE(big.src_added);
        CHECK_FALSE(big.dst_added);
        CHECK(policy.Empty());

        for (u32 i = 0; i < T::MAX_NATIVE_BLUR_TARGETS; ++i) {
            (void)policy.NoteBlurPair(0x18400000 + i * 0x1000, 64, 64,
                                      0x18400000 + i * 0x1000, 64, 64, 100 + i);
        }
        CHECK(policy.Count() == T::MAX_NATIVE_BLUR_TARGETS);
        const auto evict = policy.NoteBlurPair(0x18500000, 64, 64, 0x18500000, 64, 64, 200);
        CHECK(evict.src_added);
        CHECK(policy.Count() == T::MAX_NATIVE_BLUR_TARGETS);
        CHECK_FALSE(policy.IsNativeBlurTarget(0x18400000, 64, 64, 200));
        CHECK(policy.IsNativeBlurTarget(0x18500000, 64, 64, 200));

        policy.Reset();
        CHECK(policy.Empty());
    }
}

TEST_CASE("SubpixelCullPolicy culls flat 2D triangles missing 1x pixel centers and guards boundaries",
          "[video_core]") {
    using Policy = VideoCore::SubpixelCullPolicy;

    SECTION("Ridge Racer draw 130: keeps visible HUD quad and culls collapsed 0.5px banner") {
        const std::array<f32, 12> px = {
            47.f,   23.f,   47.f,   47.f,   23.f,   23.f,
            130.25f, 129.75f, 130.25f, 130.25f, 129.75f, 129.75f,
        };
        const std::array<f32, 12> py = {
            400.f, 400.f, 288.f, 288.f, 400.f, 288.f,
            372.f, 372.f, 28.f,  28.f,  372.f, 28.f,
        };
        const std::array<f32, 12> w = {
            1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f,
        };

        const auto d = Policy::EvaluateTriangleList(px, py, w);
        CHECK(d.any_culled);
        CHECK_FALSE(d.all_culled);
        CHECK(d.culled_triangle_mask == 0b1100ULL);
        CHECK(d.kept_vertex_count == 6);
    }

    SECTION("All-culled single quad sets all_culled on either X or Y collapse") {
        const std::array<f32, 6> px = {130.25f, 129.75f, 130.25f, 130.25f, 129.75f, 129.75f};
        const std::array<f32, 6> py = {372.f, 372.f, 28.f, 28.f, 372.f, 28.f};
        const std::array<f32, 6> w = {1.f, 1.f, 1.f, 1.f, 1.f, 1.f};
        const auto dx = Policy::EvaluateTriangleList(px, py, w);
        CHECK(dx.any_culled);
        CHECK(dx.all_culled);
        CHECK(dx.kept_vertex_count == 0);

        // Swap X and Y: vertical collapsed strip [199.75, 200.25]
        const auto dy = Policy::EvaluateTriangleList(py, px, w);
        CHECK(dy.any_culled);
        CHECK(dy.all_culled);
    }

    SECTION("Preserves intervals touching or straddling any 1x half-integer pixel center") {
        CHECK(Policy::AxisMissesNativePixelCenters(129.75f, 130.25f));
        CHECK(Policy::AxisMissesNativePixelCenters(0.0f, 0.4f));
        CHECK_FALSE(Policy::AxisMissesNativePixelCenters(129.5f, 130.0f));
        CHECK_FALSE(Policy::AxisMissesNativePixelCenters(130.0f, 130.5f));
        CHECK_FALSE(Policy::AxisMissesNativePixelCenters(129.0f, 130.0f));
        CHECK_FALSE(Policy::AxisMissesNativePixelCenters(129.4f, 129.6f));
    }

    SECTION("Rejects perspective draws (varying w) and malformed inputs") {
        const std::array<f32, 3> px = {130.25f, 129.75f, 130.25f};
        const std::array<f32, 3> py = {372.f, 372.f, 28.f};
        const std::array<f32, 3> varying_w = {1.f, 1.f, 2.f};
        const auto d = Policy::EvaluateTriangleList(px, py, varying_w);
        CHECK_FALSE(d.any_culled);
        CHECK_FALSE(d.all_culled);

        const std::array<f32, 3> bad_w = {0.f, 0.f, 0.f};
        CHECK_FALSE(Policy::EvaluateTriangleList(px, py, bad_w).any_culled);
    }
}

TEST_CASE("HD font packed pages require ordered disjoint Han cells", "[video_core][font_atlas]") {
    using P = VideoCore::FontAtlasPolicy;
    using T = P::Thresholds;
    const auto hash = [](std::span<const u8>) -> std::uint64_t { return 1; };
    P p;
    constexpr u32 length = (T::SAMPLES + 2) * T::RECORD;
    std::vector<u8> data(32 + length);
    data[4] = static_cast<u8>(length);
    data[5] = length >> 8;
    for (u32 i = 0; i < T::SAMPLES + 2; ++i) {
        u8* r = data.data() + 32 + 16 * i;
        const u32 c = i < 2 ? ' ' + i : 0x4e00 + i;
        r[0] = static_cast<u8>(c);
        r[1] = c >> 8;
        r[4] = i >= 2;
        const u32 x = i < 2 ? i * 8 : (i - 2) * 16;
        r[5] = static_cast<u8>(x);
        r[6] = x >> 8;
        r[9] = r[10] = 16;
        r[11] = 1;
    }
    p.Inspect(data, hash);
    REQUIRE(p.Finished());
    REQUIRE(p.Pages().size() == 1);
    CHECK(p.Pages()[0].cells.back().x == 496);
    CHECK(p.Pages()[0].cells.back().code == 0x4e21);
    CHECK(p.Ready(1));

    SECTION("An extra busy page stays in the background until admission is possible") {
        P::Cache cache;
        for (u32 i = 0; i < T::MAX_IMAGES; ++i)
            cache.Save({i + 1, 1});
        constexpr u64 frame = T::RETRY_FRAMES;
        REQUIRE_FALSE(cache.Find({99, 1}, p.Revision(), frame));
        REQUIRE_FALSE(cache.CanAdmit({99, 512, 512, 4}));
        REQUIRE(p.Ready(frame, false, !cache.CanAdmit({99, 512, 512, 4})));
        REQUIRE(p.Background());
        P::Schedule schedule;
        for (u32 i = 1; i < T::BUSY_INTERVAL * 4; ++i)
            CHECK_FALSE(schedule.Due(true, true, p.Background()));
        REQUIRE(schedule.Due(true, true, p.Background()));
        auto ram = data;
        ram.resize(T::SLICE);
        p.Inspect(ram, hash, &cache);
        CHECK_FALSE(p.Finished());
        REQUIRE_FALSE(cache.Find({99, 1}, p.Revision(), frame + 1));
        REQUIRE(cache.CanAdmit({99, 512, 512, 4}));
        CHECK(p.Ready(frame + 1, false, !cache.CanAdmit({99, 512, 512, 4})));
        CHECK_FALSE(p.Background());
        p.Inspect(ram, hash, &cache);
        CHECK(p.Finished());
    }

    SECTION("Truncation prevents weak matches even after a full cache hit") {
        std::vector<u8> ram;
        for (u32 n = 0; n < T::MAX_PAGES + 1; ++n) {
            auto table = data;
            for (u32 i = 2; i < T::SAMPLES + 2; ++i) {
                const auto code = 0x4e00 + n + i;
                table[32 + i * T::RECORD] = static_cast<u8>(code);
                table[33 + i * T::RECORD] = static_cast<u8>(code >> 8);
            }
            ram.insert(ram.end(), table.begin(), table.end());
        }
        p.Reset();
        const auto exact = std::span{ram}.first(T::MAX_PAGES * data.size());
        while (!p.Finished())
            p.Inspect(exact, hash);
        REQUIRE(p.Pages().size() == T::MAX_PAGES);
        P::Cache cache;
        const P::Key key{1, 512, 512, 8};
        cache.Save(key);
        REQUIRE(p.Ready(T::RETRY_FRAMES));
        while (!p.Finished())
            p.Inspect(ram, hash, &cache);
        CHECK(p.Pages().empty());
        CHECK_FALSE(cache.Find(key, p.Revision()));
    }

    SECTION("Duplicate copies of one table do not create ambiguous matches") {
        auto ram = data;
        ram.insert(ram.end(), data.begin(), data.end());
        p.Reset();
        p.Inspect(ram, hash);
        REQUIRE(p.Pages().size() == 1);
    }

    SECTION("Duplicate headers yield the slice without starving later tables") {
        std::vector<u8> ram;
        for (u32 i = 0; i < T::MAX_HEADERS; ++i)
            ram.insert(ram.end(), data.begin(), data.end());
        auto dialogue = data;
        for (u32 i = 2; i < T::SAMPLES + 2; ++i)
            dialogue[32 + i * T::RECORD + 1] = 0x50;
        ram.insert(ram.end(), dialogue.begin(), dialogue.end());
        p.Reset();
        p.Inspect(ram, hash);
        REQUIRE_FALSE(p.Finished());
        CHECK_FALSE(p.Ready(1));
        CHECK(p.Pages().empty());
        p.Inspect(ram, hash);
        REQUIRE(p.Finished());
        REQUIRE(p.Pages().size() == 2);
        CHECK(p.Pages().back().cells.front().code == 0x5002);
        const auto revision = p.Revision();
        p.Ready(T::RETRY_FRAMES);
        p.Inspect(ram, hash);
        REQUIRE_FALSE(p.Finished());
        CHECK(p.Pages().size() == 2);
        p.Inspect(ram, hash);
        CHECK(p.Finished());
        CHECK(p.Revision() == revision);
    }

    SECTION("A late dialogue table and same-size replacements recheck relevant hits") {
        auto ram = data;
        ram.resize(T::SLICE + data.size());
        auto second = ram.begin() + T::SLICE;
        std::copy(data.begin(), data.end(), second);
        for (u32 i = 2; i < T::SAMPLES + 2; ++i)
            second[32 + i * T::RECORD + 1] = 0x50;
        P::Cache cache;
        constexpr P::Key small_key{1, 256, 256, 8};
        constexpr P::Key large_key{3, 512, 512, 8};
        const auto resident = cache.Save(small_key);
        cache.Save(large_key);
        cache.Reject({2, 1}, p.Revision());
        CHECK(p.Ready(T::RETRY_FRAMES - 1));
        CHECK(p.Finished());
        CHECK(p.Ready(T::RETRY_FRAMES));
        p.Inspect(ram, hash, &cache);
        CHECK_FALSE(p.Finished());
        CHECK(p.Pages().size() == 1);
        CHECK(cache.Find({2, 1}, p.Revision()) == T::MAX_IMAGES);
        p.Inspect(ram, hash, &cache);
        REQUIRE(p.Pages().size() == 2);
        CHECK_FALSE(cache.Find({2, 1}, p.Revision()));
        CHECK_FALSE(cache.Find(large_key, p.Revision()));
        CHECK(cache.Find(small_key, p.Revision()) == resident);

        cache.Reject({2, 1}, p.Revision());
        p.Ready(2 * T::RETRY_FRAMES);
        p.Inspect(ram, hash, &cache);
        p.Inspect(ram, hash, &cache);
        CHECK(p.Pages().size() == 2);
        CHECK(cache.Find({2, 1}, p.Revision()) == T::MAX_IMAGES);
        p.Ready(3 * T::RETRY_FRAMES);
        CHECK(p.Finished());
        second[32 + 2 * T::RECORD + 1] = 0x4f;
        p.Ready(4 * T::RETRY_FRAMES);
        p.Inspect(ram, hash, &cache);
        CHECK(p.Pages().back().cells.front().code == 0x5002);
        p.Inspect(ram, hash, &cache);
        REQUIRE(p.Pages().size() == 2);
        CHECK(p.Pages().back().cells.front().code == 0x4f02);
        CHECK_FALSE(cache.Find({2, 1}, p.Revision()));
        CHECK_FALSE(cache.Find(large_key, p.Revision()));
        CHECK(cache.Find(small_key, p.Revision()) == resident);
        p.Ready(5 * T::RETRY_FRAMES);
        p.Inspect(ram, hash, &cache);
        p.Reset();
        CHECK(p.Revision() == 0);
        p.Inspect(data, hash);
        REQUIRE(p.Pages().size() == 1);
    }
    p.Reset();
    CHECK_FALSE(p.Ready(2));
    CHECK(p.Pages().empty());
    p.Inspect(std::span{data}.first(data.size() - 1), hash);
    CHECK(p.Pages().empty());
    for (const auto offset : {80, 85, 89, 91}) {
        p.Reset();
        auto bad = data;
        bad[offset] = 0;
        p.Inspect(bad, hash);
        CHECK(p.Pages().empty());
    }
    CHECK_FALSE(P::Eligible(128, 512));
    CHECK(P::Eligible(512, 1024));
    CHECK_FALSE(P::Eligible(512, 1032));
    CHECK_FALSE(P::Eligible(257, 512));
    CHECK(P::Eligible(256, 512));
}

TEST_CASE("HD leader cells preserve the number of dots drawn by the game",
          "[video_core][font_atlas]") {
    using P = VideoCore::FontAtlasPolicy;
    const P::Cell leader{0x2025, 1, 1, 16, 3};
    std::array<u8, 20 * 4> mask{};
    mask[41] = mask[42] = mask[46] = 255;
    CHECK(P::LeaderGlyph(leader, mask, 20) == 0x2025);
    mask[51] = 255;
    CHECK(P::LeaderGlyph(leader, mask, 20) == 0x2026);
    CHECK(P::LeaderGlyph(leader, mask, 16) == 0);
    CHECK(P::LeaderGlyph(leader, {}, 20) == 0);
    mask[55] = 255;
    CHECK(P::LeaderGlyph(leader, mask, 20) == 0);
    CHECK(P::LeaderGlyph({0x3002, 1, 1, 16, 3}, mask, 20) == 0x3002);
}

TEST_CASE("Only slanted exclamation marks need the extra width for lean",
          "[video_core][font_atlas]") {
    using P = VideoCore::FontAtlasPolicy;
    std::array<u8, 16 * 16> mask{};
    const P::Cell ink{0xff01, 4, 2, 8, 13};
    CHECK(P::ExclamationSlant(ink, mask, 16) == 0);
    for (u32 i = 0; i < 10; ++i)
        mask[(2 + i) * 16 + 11 - i / 2] = 255;
    CHECK(P::ExclamationSlant(ink, mask, 16) == 0);
    mask[13 * 16 + 4] = mask[14 * 16 + 5] = 255;
    CHECK(P::ExclamationSlant(ink, mask, 16) == 1);
    CHECK(P::ExclamationSlant({0xff1f, 4, 2, 8, 13}, mask, 16) == 0);
    CHECK(P::ExclamationSlant(ink, mask, 11) == 0);
    CHECK(P::ExclamationSlant(ink, {}, 16) == 0);
    // Mirror horizontally, keeping the original rows.
    for (u32 y = 0; y < 16; ++y)
        std::reverse(mask.begin() + y * 16, mask.begin() + y * 16 + 16);
    CHECK(P::ExclamationSlant({'!', 4, 2, 8, 13}, mask, 16) == -1);
    mask.fill(255);
    CHECK(P::ExclamationSlant(ink, mask, 16) == 0);
    CHECK(P::ExclamationSlant({0xff01, 0, 0, 3, 14}, mask, 16) == 0);
}

TEST_CASE("Shared punctuation sharpens boundaries without losing faint ink",
          "[video_core][font_atlas]") {
    using P = VideoCore::FontAtlasPolicy;
    // A neighbouring solid glyph must not paint into a transparent border.
    constexpr std::array<u8, 5> atlas{255, 0, 255, 0, 255};
    for (u32 k = 0; k < P::Thresholds::SCALE; ++k) {
        CHECK(P::Sample(atlas.data() + 1, 1, 1, 0, k) == 0);
        CHECK(P::Sample(atlas.data() + 1, 2, 2, 0, k) == 0);
        CHECK(P::Sample(atlas.data() + 1, 2, 2, 1, k) == 0);
    }
    CHECK(P::Sample(atlas.data() + 1, 3, 1, 0, 0) == 0);
    CHECK(P::Sample(atlas.data() + 1, 3, 1, 0, 3) == 96);
    CHECK(P::Sample(atlas.data() + 1, 3, 1, 1, 0) == 159);
    CHECK(P::Sample(atlas.data() + 1, 3, 1, 2, 3) == 0);
    CHECK(P::ContourAlpha(0) == 0);
    CHECK(P::ContourAlpha(255) == 255);
    CHECK(P::ContourAlpha(72) < 72);
    CHECK(P::ContourAlpha(150) > 150);
    for (u32 i = 1; i <= 255; ++i) {
        const auto a = static_cast<u8>(i);
        CHECK(P::ContourAlpha(a) > 0);
        CHECK(P::ContourAlpha(a) >= P::ContourAlpha(static_cast<u8>(i - 1)));
    }
}

TEST_CASE("HD font verifies independent kana and Latin pages before fitting mixed scripts",
          "[video_core][font_atlas]") {
    using P = VideoCore::FontAtlasPolicy;
    using T = P::Thresholds;
    std::vector<u8> data(32);
    const auto put = [&](u32 code, u32 index, u32 w = 16) {
        const u32 x = (index % 32) * 16, y = (index / 32) * 17;
        const auto p = data.size();
        data.resize(p + T::RECORD);
        data[p] = static_cast<u8>(code);
        data[p + 1] = static_cast<u8>(code >> 8);
        data[p + 4] = 2;
        data[p + 5] = static_cast<u8>(x);
        data[p + 6] = static_cast<u8>((y << 4) | (x >> 8));
        data[p + 7] = static_cast<u8>(y >> 4);
        data[p + 9] = static_cast<u8>(w);
        data[p + 10] = 16;
        data[p + 11] = 1;
        data[4] = static_cast<u8>(data.size() - 32);
        data[5] = static_cast<u8>((data.size() - 32) >> 8);
    };
    put(' ', 0);
    put('!', 1, 4);
    put('0', 2, 9);
    put('A', 3);
    put('z', 4, 8);
    P p;
    SECTION("Punctuation and kana can be separated from Han by an unused page") {
        put(0x3002, 5);
        for (u32 i = 0; i < T::SAMPLES; ++i)
            put(0x3041 + i, i + 6);
        put(0x3099, 38); // Combining voicing mark.
        put(0x30ab, 39);
        put(0x4e00, 40);
        put(0xe000, 5); // An icon aliases the full stop.
        put(0xff01, 41);
        put(0xff11, 42);
        put(0xff2a, 43);
        put(0xff71, 44, 8);
        p.Inspect(data, nullptr);
        REQUIRE(p.Pages().size() == 1);
        const auto& sheet = p.Pages().front();
        REQUIRE(sheet.cells.size() == 1);
        REQUIRE(sheet.Samples().size() >= T::SAMPLES);
        CHECK(sheet.Samples().front().code == 0x3041);
        CHECK(sheet.Samples().back().code == 0x30ab);
        CHECK(sheet.marks.size() == T::SAMPLES + 9);
        CHECK(sheet.marks.front().w == 4);
        CHECK(sheet.marks.back().code == 0xff71);
        CHECK((P::Key{1, 512, 512, 4}.Matches(sheet)));
        CHECK_FALSE((P::Key{2, 256, 512, 4}.Matches(sheet)));
        p.Reset();
        CHECK(p.Pages().empty());
    }
    SECTION("Only exact punctuation aliases keep one source contour") {
        put('|', 6); // The alias may also precede its fitted punctuation.
        put(0x3001, 6);
        put(0x3002, 6);
        for (u32 i = 0; i < T::SAMPLES; ++i)
            put(0x3041 + i, i + 10);
        put(0xff0c, 7);
        put(0xff5c, 7);
        p.Inspect(data, nullptr);
        REQUIRE(p.Pages().size() == 1);
        const auto& sheet = p.Pages().front();
        CHECK(sheet.Samples().size() == T::SAMPLES);
        CHECK(sheet.marks.size() == T::SAMPLES + 4);
        REQUIRE(sheet.contours.size() == 2);
        CHECK((sheet.contours[0] == P::Cell{0, 96, 0, 16, 16}));
        CHECK((sheet.contours[1] == P::Cell{0, 112, 0, 16, 16}));
    }
    SECTION("Partial overlaps, icons and text veto shared contours in either order") {
        put('|', 5);
        put(0x3001, 5);
        put(0x3002, 5, 15);
        put(0x300c, 6);
        put(0x300d, 6);
        for (u32 i = 0; i < T::SAMPLES; ++i)
            put(0x3041 + i, i + 10);
        put(0xe000, 6);
        put(0xe001, 7);
        put(0xff0c, 7);
        put(0xff0e, 3);
        put(0xff1a, 8);
        put(0xff1b, 8);
        put(0xff5c, 7);
        put(0xffff, 8); // A missing-glyph sentinel can follow an exact pair.
        p.Inspect(data, nullptr);
        REQUIRE(p.Pages().size() == 1);
        CHECK(p.Pages().front().contours.empty());
        CHECK(p.Pages().front().marks.size() == T::SAMPLES + 3);
    }
    SECTION("Latin letters qualify without Han, aliases do not count as evidence") {
        for (u32 i = 0; i < T::SAMPLES - 3; ++i)
            put(0xff21 + i + (i >= 26 ? 6 : 0), i + 5);
        p.Inspect(data, nullptr);
        REQUIRE(p.Pages().size() == 1);
        CHECK(p.Pages().front().cells.empty());
        CHECK(p.Pages().front().Samples().size() == T::SAMPLES);
        CHECK(p.Pages().front().Samples().front().w == 9);
        put(0xe000, 15);
        p.Reset();
        p.Inspect(data, nullptr);
        CHECK(p.Pages().empty());
    }
    SECTION("Icons, spaces, combining marks and sparse tables alone cannot qualify") {
        for (u32 i = 0; i < T::SAMPLES; ++i)
            put(0xe000 + i, 5 + i);
        p.Inspect(data, nullptr);
        CHECK(p.Pages().empty());
    }
}

TEST_CASE("HD font metadata supports nonzero first pages and wide sheets", "[video_core][font_atlas]") {
    using P = VideoCore::FontAtlasPolicy;
    using T = P::Thresholds;
    constexpr u32 glyphs = 3121;
    constexpr u32 length = (glyphs + 3) * T::RECORD;
    std::vector<u8> data(32 + length);
    data[4] = static_cast<u8>(length);
    data[5] = length >> 8;
    const auto put = [&](u32 i, u32 code, u8 page, u32 x, u32 y) {
        auto* r = data.data() + 32 + T::RECORD * i;
        r[0] = static_cast<u8>(code);
        r[1] = static_cast<u8>(code >> 8);
        r[4] = page;
        r[5] = static_cast<u8>(x);
        r[6] = static_cast<u8>((x >> 8) | (y << 4));
        r[7] = static_cast<u8>(y >> 4);
        r[9] = r[10] = 16;
        r[11] = 1;
    };
    put(0, ' ', 2, 0, 136);
    put(1, '!', 2, 16, 136);
    for (u32 i = 0; i < glyphs; ++i)
        put(i + 2, 0x4e00 + i, 0, i % 64 * 16, i / 64 * 17);
    put(glyphs + 2, 0xff01, 2, 32, 136);
    P p;
    p.Inspect(data, nullptr);
    REQUIRE(p.Pages().size() == 1);
    const auto& cells = p.Pages().front().cells;
    REQUIRE(cells.size() == glyphs);
    CHECK(cells[63].x == 1008);
    CHECK(cells.back().y == 816);
    CHECK(p.Pages().front().marks.empty()); // The punctuation-only sheet is unverified.
    SECTION("A narrow mark and a fullwidth mark leave the 32 Han samples unchanged") {
        put(0, ' ', 0, 0, 850);
        put(1, '!', 0, 16, 859);
        data[32 + T::RECORD + 9] = 4;
        put(glyphs + 2, 0xff01, 0, 0, 1008);
        p.Reset();
        p.Inspect(data, nullptr);
        REQUIRE(p.Pages().size() == 1);
        const auto& page = p.Pages().front();
        REQUIRE(page.cells.size() == glyphs);
        REQUIRE(page.marks.size() == 2);
        CHECK(page.marks[0].code == '!');
        CHECK(page.marks[0].w == 4);
        CHECK(page.marks[1].code == 0xff01);
        CHECK(page.marks[1].y + page.marks[1].h == T::MAX_SIDE);

        // An alias of a space or a Han cell must never be overwritten.
        put(1, '!', 0, 0, 864);
        put(glyphs + 2, 0xff01, 0, 0, 0);
        p.Reset();
        p.Inspect(data, nullptr);
        REQUIRE(p.Pages().size() == 1);
        CHECK(p.Pages().front().marks.empty());
        REQUIRE(p.Pages().front().cells.size() == glyphs - 1);
        CHECK(p.Pages().front().cells.front().code == 0x4e01);
        // A non-punctuation alias straddles two cells, with no other marks on the sheet.
        put(0, ' ', 2, 0, 136);
        put(1, '!', 2, 16, 136);
        put(glyphs + 2, 0xf000, 0, 8, 0);
        p.Reset();
        p.Inspect(data, nullptr);
        REQUIRE(p.Pages().size() == 1);
        REQUIRE(p.Pages().front().cells.size() == glyphs - 2);
        CHECK(p.Pages().front().cells.front().code == 0x4e02);
        put(0, ' ', 2, 0, 136);
        put(1, '!', 2, 16, 136);
        put(glyphs + 2, 0xff01, 2, 32, 136);
    }
    CHECK(P::BatchSize(16, 16) == 1024);
    CHECK(P::BatchSize(32, 32) == 256);
    CHECK(P::BatchSize(9, 16) == 0);
    for (u32 w = T::MIN_CELL; w <= T::MAX_CELL; ++w) {
        for (u32 h = T::MIN_CELL; h <= T::MAX_CELL; ++h) {
            const u32 n = P::BatchSize(w, h);
            CHECK(n > 0);
            CHECK(n % T::COLUMNS == 0);
            CHECK(n * w * h * T::SCALE * T::SCALE <= T::BATCH_BYTES);
        }
    }
    for (u32 x : {991u, 1009u}) {
        p.Reset();
        put(65, 0x4e00 + 63, 0, x, 0);
        p.Inspect(data, nullptr);
        CHECK(p.Pages().empty());
    }
}

TEST_CASE("HD font repeat probes leave shader fallback unchanged", "[video_core][font_atlas]") {
    using P = VideoCore::FontAtlasPolicy;
    Vulkan::UiHd::Draw d{1024, 1024, 40, 40, true, false, true, false, true, false, true, true};
    CHECK(Vulkan::UiHd::Select(7, d) == 0);
    CHECK(P::MayProbe(7, d, true, true));
    CHECK_FALSE(P::MayProbe(7, d, false, true));
    CHECK_FALSE(P::MayProbe(7, d, true, false));
    CHECK_FALSE(P::MayProbe(6, d, true, true));
    CHECK_FALSE(P::MayProbe(0, d, true, true));
    d.flat = true;
    CHECK(P::MayProbe(7, d, true, false));
    CHECK(Vulkan::UiHd::Select(7, d) == 0);
    for (auto field : {&d.single_plain_texture, &d.original, &d.alpha_mask, &d.source_over,
                       &d.alpha_only}) {
        *field = false;
        CHECK_FALSE(P::MayProbe(7, d, true, false));
        *field = true;
    }
    d.scale_x_eighths = 15;
    CHECK_FALSE(P::MayProbe(7, d, true, true));
}

TEST_CASE("HD font cache invalidation and LRU eviction", "[video_core][font_atlas]") {
    using P = VideoCore::FontAtlasPolicy;
    P::Cache cache;
    cache.Reject({1, 2}, 4);
    CHECK(cache.Find({1, 2}, 4) == P::Thresholds::MAX_IMAGES);
    CHECK_FALSE(cache.Find({1, 2}, 5));
    CHECK_FALSE(cache.Find({1, 3}, 4));
    for (u32 i = 0; i < P::Thresholds::MAX_IMAGES; ++i)
        CHECK(cache.Save({i, 4}) == i);
    CHECK(cache.Find({0, 4}, 4) == 0u);
    CHECK(cache.Save({16, 4}) == 1u);
    CHECK_FALSE(cache.Find({1, 4}, 4));
    CHECK_FALSE(cache.Find({0, 5}, 4));
    cache.Reset();
    CHECK_FALSE(cache.Find({16, 4}, 4));
    CHECK_FALSE(cache.Find({1, 2}, 4));
}

TEST_CASE("HD font discovery backs off on unchanged draws", "[video_core][font_atlas]") {
    using P = VideoCore::FontAtlasPolicy;
    using T = P::Thresholds;
    P policy;
    u64 frame = 5;
    policy.Started(frame);
    for (u32 delay : {T::RETRY_FRAMES, 2 * T::RETRY_FRAMES, 4 * T::RETRY_FRAMES,
                      8 * T::RETRY_FRAMES, T::MAX_RETRY_FRAMES, T::MAX_RETRY_FRAMES}) {
        policy.Inspect({}, nullptr);
        REQUIRE(policy.Finished());
        CHECK_FALSE(policy.Ready(frame + delay - 1));
        CHECK(policy.Finished());
        frame += delay;
        CHECK_FALSE(policy.Ready(frame));
        CHECK_FALSE(policy.Finished());
    }
    policy.Reset();
    policy.Started(0);
    policy.Inspect({}, nullptr);
    CHECK_FALSE(policy.Ready(T::RETRY_FRAMES, false, true));
    CHECK_FALSE(policy.Finished());
    CHECK(policy.Background());
    CHECK_FALSE(policy.Ready(T::RETRY_FRAMES + 1, false, true));
    CHECK(policy.Background());
    CHECK_FALSE(policy.Ready(T::RETRY_FRAMES + 2));
    CHECK_FALSE(policy.Background());
}

TEST_CASE("HD font background discovery keeps its full slice before the first page",
          "[video_core][font_atlas]") {
    using P = VideoCore::FontAtlasPolicy;
    P policy;
    policy.Started(0);
    policy.Inspect({}, nullptr);
    CHECK_FALSE(policy.Ready(P::T::RETRY_FRAMES, false, true));
    REQUIRE(policy.Background());
    const std::vector<u8> ram(P::T::SLICE);
    policy.Inspect(ram, nullptr);
    CHECK(policy.Finished());
}

TEST_CASE("HD font scans make progress after normal waits and during busy composition",
          "[video_core][font_atlas]") {
    using P = VideoCore::FontAtlasPolicy;
    P::Schedule schedule;
    for (unsigned i = 0; i < 100; ++i)
        CHECK_FALSE(schedule.Due(false, true));
    CHECK(schedule.Due(true, false));
    for (unsigned i = 1; i < P::Thresholds::BUSY_INTERVAL; ++i)
        CHECK_FALSE(schedule.Due(true, true));
    CHECK(schedule.Due(true, true));
    CHECK_FALSE(schedule.Due(true, true));
    schedule.Reset();
    CHECK(schedule.Due(true, false));
}

TEST_CASE("HD font keeps five small sheets within the four large sheet budget",
          "[video_core][font_atlas]") {
    using P = VideoCore::FontAtlasPolicy;
    P::Cache cache;
    for (u32 i = 0; i < 5; ++i) {
        P::Key key{i, 512, 512, 4};
        REQUIRE(cache.CanAdmit(key));
        cache.Save(key);
    }
    CHECK_FALSE(cache.CanAdmit({6, 512, 512, 4}));
    cache.Reset();
    for (u32 i = 0; i < 4; ++i) {
        P::Key key{i, 1024, 1024, 4};
        REQUIRE(cache.CanAdmit(key));
        cache.Save(key);
    }
    const P::Key small{6, 512, 512, 4};
    CHECK_FALSE(cache.CanAdmit(small));
    for (u32 f = 1; f <= P::T::KEEP_FRAMES; ++f)
        REQUIRE(cache.Find({0, 1024, 1024, 4}, 1, f));
    REQUIRE(cache.CanAdmit(small));
    const auto slot = cache.Save(small);
    CHECK(cache.Resident(slot));
    CHECK(cache.Find({0, 1024, 1024, 4}, 1));
    CHECK_FALSE(cache.Find({1, 1024, 1024, 4}, 1));
    CHECK(cache.Find({2, 1024, 1024, 4}, 1));
    CHECK(cache.Find({3, 1024, 1024, 4}, 1));
}

TEST_CASE("HD font over-capacity draws stabilize and admit a new scene", "[video_core][font_atlas]") {
    using P = VideoCore::FontAtlasPolicy;
    for (const u64 interval : {1u, 2u, 4u}) {
        P::Cache cache;
        unsigned jobs{};
        std::optional<P::Key> pending;
        for (u64 frame = 0; frame < 120; ++frame) {
            if (pending) {
                REQUIRE(cache.CanAdmit(*pending));
                cache.Save(*pending);
                pending.reset();
            }
            if (frame % interval)
                continue;
            for (unsigned i = 0; i <= P::T::MAX_IMAGES; ++i) {
                // After warm-up the missing page is visited first.
                const P::Key key{(i + (frame < 20)) % (P::T::MAX_IMAGES + 1), 1};
                if (!cache.Find(key, 1, frame) && !pending && cache.CanAdmit(key)) {
                    pending = key;
                    ++jobs;
                }
            }
        }
        CHECK(jobs == P::T::MAX_IMAGES);
        cache.Find({99, 1}, 1, 120);
        CHECK_FALSE(cache.CanAdmit({99, 512, 512, 4}));
        cache.Find({99, 1}, 1, 121);
        CHECK(cache.CanAdmit({99, 512, 512, 4}));
    }
}

TEST_CASE("HD font uploads reuse only the same content and geometry", "[video_core][font_atlas]") {
    using P = VideoCore::FontAtlasPolicy;
    P::Cache cache;
    const P::Key key{77, 256, 128, 4};
    const auto slot = cache.Save(key);
    for (u64 frame = 1; frame <= 120; ++frame) {
        CHECK(cache.Find({77, 256, 128, 4}, 1, frame) == slot);
    }
    CHECK_FALSE(cache.Find({78, 256, 128, 4}, 1));
    CHECK_FALSE(cache.Find({77, 128, 256, 4}, 1));
    CHECK_FALSE(cache.Find({77, 256, 128, 8}, 1));
    CHECK(cache.Resident(slot));
    cache.Revalidate({{256, 128, 4, 77, {}}}, {});
    CHECK_FALSE(cache.Resident(slot));
    CHECK_FALSE(cache.Find(key, 2));
}

TEST_CASE("HD font page eviction does not exhaust verification", "[video_core][font_atlas]") {
    using P = VideoCore::FontAtlasPolicy;
    using T = P::Thresholds;
    P policy;
    P::Cache cache;
    constexpr auto pages = T::MAX_IMAGES + 1;
    for (u32 frame = 0; frame < 3 * T::MAX_FAILURES; ++frame) {
        const P::Key key{frame % pages, 1};
        REQUIRE_FALSE(cache.Find(key, pages));
        REQUIRE(policy.CanAttempt(frame));
        REQUIRE(cache.Save(key) < T::MAX_IMAGES);
        policy.Succeeded();
    }
    for (u32 i = 1; i < T::MAX_FAILURES; ++i)
        policy.Failed(400);
    CHECK(policy.CanAttempt(400));
    policy.Succeeded();
    for (u32 i = 0; i < T::MAX_FAILURES; ++i) {
        REQUIRE(policy.CanAttempt(401));
        policy.Failed(401);
    }
    CHECK_FALSE(policy.CanAttempt(401 + T::RETRY_FRAMES - 1));
    CHECK(policy.CanAttempt(401 + T::RETRY_FRAMES));
}

TEST_CASE("HD font allocation deferral preserves resident pages", "[video_core][font_atlas]") {
    using P = VideoCore::FontAtlasPolicy;
    P policy;
    P::Cache cache;
    const auto resident = cache.Save({1, 1});
    policy.Defer(10);
    CHECK_FALSE(policy.CanAttempt(11));
    CHECK(cache.Find({1, 1}, 1) == resident);
    CHECK_FALSE(cache.Find({2, 1}, 1));
    CHECK(policy.CanAttempt(10 + P::Thresholds::RETRY_FRAMES));
    policy.Defer(400);
    policy.Reset();
    CHECK(policy.CanAttempt(401));
}

TEST_CASE("HD font masks reject flat, mismatched and ambiguous samples", "[video_core][font_atlas]") {
    using P = VideoCore::FontAtlasPolicy;
    const P::Cell c{0x8b66, 0, 0, 16, 16};
    std::array<u8, 256> x{}, y{};
    CHECK(P::Similarity(x, 16, c, x) == 0);
    for (u32 i = 0; i < 16; ++i) {
        x[16 * i + i] = 255;
        y[16 * i + 15 - i] = 255;
    }
    CHECK(P::Similarity(x, 16, c, x) > 0.99);
    CHECK(P::Similarity(x, 16, c, y) < 0.15);
    CHECK(P::Similarity(x, 15, c, x) == 0);
    CHECK(P::Matches(30, 23, 12));
    CHECK_FALSE(P::Matches(20, 23, 12));
    CHECK_FALSE(P::Matches(31, 23, 22));
    CHECK_FALSE(P::Matches(32, 5, 1));
}

TEST_CASE("HD font standard sheets require valid TGLP and CMAP bounds", "[video_core][font_atlas]") {
    using P = VideoCore::FontAtlasPolicy;
    const auto hash = [](std::span<const u8> bytes) -> std::uint64_t { return bytes.size(); };
    constexpr u32 map = 84 + 32768;
    std::vector<u8> data(map + 28);
    auto write = [&](u32 pos, u32 n) {
        for (u32 i = 0; i < 4; ++i)
            data[pos + i] = static_cast<u8>(n >> (i * 8));
    };
    std::memcpy(data.data(), "CFNU", 4);
    write(4, 0x14feff);
    write(12, map + 28);
    std::memcpy(data.data() + 20, "FINF", 4);
    write(24, 32);
    write(36, 0x1000 + 60);
    write(44, 0x1000 + map + 8);
    std::memcpy(data.data() + 52, "TGLP", 4);
    write(56, map - 52);
    write(60, 0x1010);
    write(64, 32768);
    write(68, 0xb0001);
    write(72, 0xf000f);
    write(76, 0x1000100);
    write(80, 0x1000 + 84);
    std::memcpy(data.data() + map, "CMAP", 4);
    write(map + 4, 28);
    write(map + 8, 0x8b668b66);
    const auto scan = [&](P& policy) {
        policy.Inspect(data, hash);
        // A valid TGLP ends this slice. Publish only after scanning the rest of the buffer.
        if (!policy.Finished()) {
            CHECK(policy.Pages().empty());
            policy.Inspect(data, hash);
        }
        REQUIRE(policy.Finished());
    };
    for (u32 kind = 0; kind < 3; ++kind) {
        P p;
        write(map + 12, kind);
        write(map + 20, kind == 2 ? 0x8b660001 : 16);
        write(map + 24, 16);
        scan(p);
        REQUIRE(p.Pages().size() == 1);
        CHECK(p.Pages()[0].hash == 32768);
        const auto& cell = p.Pages()[0].cells.at(0);
        CHECK(cell.code == 0x8b66);
        CHECK(cell.x == 18);
        CHECK(cell.y == 18);
        const auto held = p.Snapshot();
        REQUIRE(held.get() == &p.Pages());
        p.Reset();
        CHECK_FALSE(p.Snapshot());
        CHECK(held->front().cells.at(0).code == 0x8b66);
    }
    SECTION("A uniquely mapped FINF missing-glyph cell remains original") {
        P alternate;
        write(30, 16);
        scan(alternate);
        CHECK(alternate.Pages().empty());
        write(30, 0);
    }
    SECTION("Exact sheets also accept isolated digits, Latin and Japanese text") {
        for (u32 code : {0x30u, 0x61u, 0x3042u, 0x30a2u, 0xff72u, 0xff18u, 0xff3au}) {
            P sheet;
            write(map + 8, code | (code << 16));
            write(map + 12, 2);
            write(map + 20, (code << 16) | 1);
            write(map + 24, 16);
            scan(sheet);
            REQUIRE(sheet.Pages().size() == 1);
            REQUIRE(sheet.Pages().front().marks.size() == 1);
            CHECK(sheet.Pages().front().marks.front().code == code);
        }
        write(map + 8, 0x8b668b66);
        write(map + 20, 0x8b660001);
    }
    SECTION("Exact sheet hashes allow punctuation without Han, but never an alias") {
        P marks;
        write(map + 8, 0x30023001); // Ideographic comma and full stop.
        write(map + 12, 1);
        write(map + 20, 0x00110010);
        scan(marks);
        REQUIRE(marks.Pages().size() == 1);
        CHECK(marks.Pages().front().cells.empty());
        REQUIRE(marks.Pages().front().marks.size() == 2);
        CHECK(marks.Pages().front().marks[1].code == 0x3002);
        marks.Reset();
        write(map + 20, 0x00100010);
        scan(marks);
        CHECK(marks.Pages().empty());
        write(map + 8, 0x8b668b66);
        write(map + 12, 2);
        write(map + 20, 0x8b660001);
    }
    P p;
    write(map + 16, 0x1000 + map + 8);
    scan(p);
    CHECK(p.Pages().empty());
    p.Reset();
    write(map + 16, 0);
    write(80, 0x1000 + 85);
    scan(p);
    CHECK(p.Pages().empty());
}

TEST_CASE("RAVU-Lite weights preserve flat colours in all four phases", "[video_core][scaling]") {
    constexpr auto& table = VideoCore::RavuLite::Weights;
    STATIC_REQUIRE(sizeof(table) == 23040);
    for (std::size_t row = 0; row < 288; ++row) {
        const auto tap = [&](std::size_t i, std::size_t phase) {
            return std::bit_cast<float>(table[row * 20 + i * 4 + phase]);
        };
        for (std::size_t phase = 0; phase < 4; ++phase) {
            float sum = tap(4, phase);
            for (std::size_t i = 0; i < 4; ++i)
                sum += tap(i, phase) + tap(i, 3 - phase);
            CHECK(std::abs(sum - 1.f) < .0005f);
        }
    }
}

TEST_CASE("Bounded sprite modes survive shader keys and both shader generators", "[video_core]") {
    using namespace Pica::Shader;
    using Key = Pica::Shader::TextureConfig;
    using Source = Pica::TexturingRegs::TevStageConfig::Source;
    using Type = Pica::TexturingRegs::TextureConfig::TextureType;
    Pica::RegsInternal regs{};
    regs.lighting.disable.Assign(1);
    regs.framebuffer.output_merger.alphablend_enable.Assign(1);
    regs.texturing.main_config.texture0_enable.Assign(1);
    regs.texturing.texture0.type.Assign(Type::Texture2D);
    regs.texturing.tev_stage0.color_source1.Assign(Source::Texture0);
    Profile profile{};
    profile.is_vulkan = 1;
    const UserConfig user{};
    for (const u8 mode : {Key::EdgeSprite, Key::EdgeBatch, Key::RavuSprite, Key::RavuBatch}) {
        FSConfig fs{regs};
        fs.texture.SetUiHd(mode);
        REQUIRE(fs.texture.ReconstructSprite());
        CHECK(fs.UsesSpirvIncompatibleConfig());
        CHECK_FALSE(fs.texture.IsBoundedSprite());
        const auto glsl = Generator::GLSL::GenerateFragmentShader(fs, user, profile);
        const bool batch = mode == Key::EdgeBatch || mode == Key::RavuBatch;
        CHECK((glsl.find("round(vec4(texcoord1, texcoord2))") != std::string::npos) == batch);
        CHECK((glsl.find("round(tex_size[1]") != std::string::npos) == !batch);
        CHECK((glsl.find("texelFetch(texture_buffer_lut_rgba, idx + 4)") != std::string::npos) ==
              (mode >= Key::RavuSprite));
        CHECK((glsl.find("float slope") != std::string::npos) == (mode < Key::RavuSprite));
        CHECK((glsl.find("texelFetch(tex0, ij.zw") != std::string::npos) == (mode < Key::RavuSprite));
        CHECK((glsl.find("ivec2 src = ivec2(floor(p") != std::string::npos) == (mode >= Key::RavuSprite));
        if (const char* dir = std::getenv("AZAHAR_DUMP_TEST_SPV"); dir && *dir)
            std::ofstream(std::string(dir) + "/sprite_" + std::to_string(mode) + ".frag") << glsl;
        fs.texture.rows_from_top.Assign(1);
        const auto flip = Generator::GLSL::GenerateFragmentShader(fs, user, profile);
        CHECK((flip.find("cell.wy") != std::string::npos) == batch);
    }
    using Policy = VideoCore::SpritePolicy;
    using Atlas = Policy::AtlasSource;
    CHECK(Policy::SelectAtlas(false, false) == Atlas::Regular);
    CHECK(Policy::SelectAtlas(false, true) == Atlas::Regular);
    CHECK(Policy::SelectAtlas(true, true) == Atlas::FilteredEdges);
    CHECK(Policy::SelectAtlas(true, false) == Atlas::NativeOnly);
    CHECK(Policy::FilterRadius(true) == 2);
    CHECK(VideoCore::SpritePolicy::FilterRadius(false) == 3);
    CHECK(Key::UsesBaseEdges(Key::FilteredSprite));
    CHECK_FALSE(Key::UsesBaseEdges(Key::SharpSprite));
    std::string filtered_batch_body;
    for (const u8 mode : {Key::LinearBatch, Key::SharpBatch, Key::FilteredBatch}) {
        FSConfig fs{regs};
        fs.texture.SetUiHd(mode);
        REQUIRE(fs.texture.ui_hd.Value() == mode);
        CHECK(fs.UsesSpirvIncompatibleConfig());
        CHECK(fs.texture.IsSpriteBatch());
        Vulkan::StandInConfig temporary{};
        u32 variant = 0;
        REQUIRE(Vulkan::StandInConfigure(fs, user, Type::Texture2D, 0, temporary, variant));
        const bool filtered = mode == Key::FilteredBatch;
        CHECK(Key::UsesBaseEdges(mode) == filtered);
        CHECK(temporary.units[0].w == (filtered ? 5 : 4));
        const auto glsl = Generator::GLSL::GenerateFragmentShader(fs, user, profile);
        CHECK(glsl.find("round(vec4(texcoord1, texcoord2))") != std::string::npos);
        CHECK(glsl.find("clamp(p, cell.xy, cell.zw)") != std::string::npos);
        CHECK((glsl.find("fwidth(p)") != std::string::npos) == (mode != Key::LinearBatch));
        CHECK((glsl.find("textureLod(tex1, uv") != std::string::npos) == filtered);
        CHECK((glsl.find("distanceToEdge") != std::string::npos) == filtered);
        CHECK((glsl.find("tex_size[2].w") != std::string::npos) == filtered);
        CHECK(glsl.find("texture_buffer_lut_rgba, idx + 4") == std::string::npos);
        if (const char* dir = std::getenv("AZAHAR_DUMP_TEST_SPV"); dir && *dir)
            std::ofstream(std::string(dir) + "/sprite_" + std::to_string(mode) + ".frag") << glsl;
        if (filtered) {
            // Only the source of the cell bounds may differ. In particular,
            // the sharp transform and the original/filtered split must match.
            const auto start = glsl.find("if (tex_size[2].w", glsl.find("vec4 cell ="));
            REQUIRE(start != std::string::npos);
            const auto end = glsl.find("vec4 sampleTexUnit1()", start);
            REQUIRE(end != std::string::npos);
            filtered_batch_body = glsl.substr(start, end - start);
            CHECK(filtered_batch_body.find("innerEdge") != std::string::npos);
            continue; // A scaled color attachment never uses native ETC block orientation.
        }
        fs.texture.rows_from_top.Assign(1);
        CHECK(Generator::GLSL::GenerateFragmentShader(fs, user, profile).find("cell.wy") !=
              std::string::npos);
    }
    for (const u8 mode : {Key::BoundedSprite, Key::SharpSprite, Key::FilteredSprite,
                          Key::PixelCoverage, Key::SharpText, Key::BoundedText}) {
        const bool text = mode == Key::SharpText || mode == Key::BoundedText;
        const bool bounded = mode != Key::PixelCoverage && mode != Key::SharpText;
        FSConfig fs{regs};
        fs.texture.SetUiHd(mode);
        REQUIRE(fs.texture.IsBoundedSprite() == bounded);
        CHECK(fs.texture.SharpensText() == text);
        CHECK_FALSE(fs.texture.ReconstructSprite());
        Vulkan::StandInConfig temporary{};
        u32 variant = 0;
        REQUIRE(Vulkan::StandInConfigure(fs, user, Type::Texture2D, 0, temporary, variant));
        CHECK(temporary.units[0].w == (mode == Key::FilteredSprite ? 3 : bounded ? 2 : 0));
        CHECK_FALSE(fs.texture.ReconstructUiContour());
        const auto glsl = Generator::GLSL::GenerateFragmentShader(fs, user, profile);
        CHECK((glsl.find("tex_size[1].zw") != std::string::npos) ==
              (bounded && mode != Key::FilteredSprite));
        CHECK((glsl.find("round(tex_size[1] * tex_size[2].xyxy") != std::string::npos) ==
              (mode == Key::FilteredSprite));
        CHECK((glsl.find("1.0 / clamp(fwidth(p)") != std::string::npos) ==
              (mode == Key::PixelCoverage));
        CHECK((glsl.find("fwidth(text.a)") != std::string::npos) == text);
        if (text) {
            CHECK(glsl.find("textureGather") == std::string::npos);
            REQUIRE(glsl.find("textureLod(tex0,") != std::string::npos);
            CHECK(glsl.find("textureLod(tex0,") == glsl.rfind("textureLod(tex0,"));
        }
        CHECK((glsl.find("tex_size[2].xy") != std::string::npos) == (mode == Key::FilteredSprite));
        CHECK((glsl.find("fwidth(p)") != std::string::npos) ==
              (mode == Key::SharpSprite || mode == Key::FilteredSprite || !bounded || text));
        if (mode == Key::FilteredSprite)
            CHECK(glsl.find(filtered_batch_body) != std::string::npos);
        CHECK((glsl.find("distanceToEdge") != std::string::npos) == (mode == Key::FilteredSprite));
        CHECK((glsl.find("tex_size[2].w") != std::string::npos) == (mode == Key::FilteredSprite));
        const auto spv = Generator::SPIRV::GenerateFragmentShader(fs, profile, false);
        REQUIRE_FALSE(spv.empty());
        CHECK(spv.front() == 0x07230203);
        if (const char* dir = std::getenv("AZAHAR_DUMP_TEST_SPV"); dir && *dir) {
            const auto name = std::string(dir) + "/sprite_" + std::to_string(mode);
            std::ofstream(name + ".frag") << glsl;
            std::ofstream(name + ".spv", std::ios::binary)
                .write(reinterpret_cast<const char*>(spv.data()), spv.size() * sizeof(u32));
        }
    }
}

TEST_CASE("Deferred texture regions respect the effective sampler", "[video_core]") {
    using namespace VideoCore::Sampling;
    CHECK(FetchRadius(false, false, true, false, false) == 0);
    CHECK(FetchRadius(true, false, true, false, false) == 1);
    CHECK(FetchRadius(true, true, true, false, false) < 0);
    CHECK(FetchRadius(true, true, false, false, false) == 1);
    CHECK(FetchRadius(false, false, false, true, false) < 0);
    CHECK(FetchRadius(false, true, false, false, true) < 0);
    for (const u32 scale : {1u, 5u}) {
        const u32 size = 256 * scale;
        const auto axis = [=](float x, Config::WrapMode wrap) {
            return SampledAxis(x, x, static_cast<float>(scale), size, 0, wrap);
        };
        const auto first = axis(0, Config::ClampToEdge);
        CHECK(first.begin == 0);
        CHECK(first.end == 1);
        const auto last = axis(256, Config::ClampToEdge);
        CHECK(last.begin == size - 1);
        CHECK(last.end == size);
        const auto middle = axis(100, Config::ClampToEdge);
        CHECK(middle.begin == 100 * scale);
        CHECK(middle.end == middle.begin + 1);
        for (auto wrap : {Config::Repeat, Config::MirroredRepeat, Config::Repeat2}) {
            const auto seam = axis(256, wrap);
            CHECK(seam.begin == 0);
            CHECK(seam.end == size);
            CHECK(axis(120, wrap).begin == 120 * scale);
        }
        const auto normal = SampledAxis(10, 20, float(scale), size, 1, Config::ClampToEdge);
        CHECK(normal.begin == 10 * scale - 1);
        CHECK(normal.end == 20 * scale + 1);
    }
}

TEST_CASE("One accelerated draw must stay on a single stream lap", "[video_core]") {
    using P = Vulkan::ResourcePoolPolicy;
    const auto bytes = P::DrawBytes(6000, 768, true, 0, 256, 64);
    CHECK(bytes == 8000);
    CHECK(P::FitDraw(8192, 1024, bytes) == P::DrawFit::Wrap);
    CHECK(P::FitDraw(8192, 192, bytes) == P::DrawFit::Fits);
    CHECK(P::FitDraw(8192, 193, bytes) == P::DrawFit::Wrap);
    CHECK(P::FitDraw(4096, 0, bytes) == P::DrawFit::TooLarge);
    CHECK(P::DrawBytes(6000, 192, false, 1, 256, 64) ==
          P::DrawBytes(6000, 192, false, 0, 256, 64) + 384);
}

TEST_CASE("Pass timestamps are necessary for automatic depth trials", "[video_core]") {
    CHECK_FALSE(Vulkan::DepthFirstPolicy::EnabledByDefault(0));
    CHECK_FALSE(Vulkan::DepthFirstPolicy::EnabledByDefault(20));
    CHECK(Vulkan::DepthFirstPolicy::EnabledByDefault(21));
    CHECK(Vulkan::DepthFirstPolicy::EnabledByDefault(50));
}

TEST_CASE("Texture overrides and sprite sampling have separate scopes", "[video_core]") {
    using namespace VideoCore::Sampling;
    CHECK(Resolve(Config::Nearest, Mode::Linear) == Config::Linear);
    CHECK(Resolve(Config::Linear, Mode::NearestNeighbor) == Config::Nearest);
    for (auto mode : {Mode::GameControlled, Mode::Smart, Mode::SharpBilinear}) {
        CHECK(Resolve(Config::Nearest, mode) == Config::Nearest);
        CHECK(Resolve(Config::Linear, mode) == Config::Linear);
    }
}

TEST_CASE("Two materials can decode one shared PNG and charge preload once", "[video_core]") {
    Frontend::ImageInterface codec;
    VideoCore::CustomTexture map{codec};
    map.type = VideoCore::MapType::Color;
    map.file_format = VideoCore::CustomFileFormat::PNG;
    const auto dir = std::filesystem::temp_directory_path() /
                     ("gp_color_" + std::to_string(std::random_device{}()));
    REQUIRE(std::filesystem::create_directory(dir));
    const auto file = dir / "shared.png";
    SCOPE_EXIT({
        std::error_code ec;
        std::filesystem::remove(file, ec);
        std::filesystem::remove(dir, ec);
    });
    map.path = file.string();
    const std::array<u8, 8> pixels{1, 2, 3, 255, 4, 5, 6, 128};
    REQUIRE(codec.EncodePNG(map.path, 1, 2, pixels));
    VideoCore::Material a{}, b{};
    a.AddMapTexture(&map);
    b.AddMapTexture(&map);
    auto task = std::async(std::launch::async, [&] { a.LoadFromDisk(true); });
    b.LoadFromDisk(true);
    task.get();
    REQUIRE(a.IsDecoded());
    REQUIRE(b.IsDecoded());
    CHECK(a.size + b.size == pixels.size());
    CHECK(a.width == 1);
    CHECK(b.height == 2);
    CHECK(map.data == std::vector<u8>{4, 5, 6, 128, 1, 2, 3, 255});
}

TEST_CASE("Texture pack uploads publish all ready mips together", "[video_core]") {
    using namespace VideoCore;
    Frontend::ImageInterface codec;
    CustomTexture big{codec}, small{codec};
    big.data.resize(2048 * 2048 * 4);
    small.data.resize(1024 * 1024 * 4);
    Material base{}, mip{};
    base.textures[0] = &big;
    mip.textures[0] = &small;
    base.state = DecodeState::Pending;
    mip.state = DecodeState::Decoded;
    CustomTextureQueue queue;
    queue.Enqueue(1, 1, &mip, {});
    queue.Enqueue(1, 0, &base, {});
    queue.Enqueue(2, 0, &mip, {});
    std::vector<u32> order;
    const auto upload = [&](const CustomUpload& job) {
        order.push_back(job.slot);
        if (job.slot == 1) {
            CHECK(job.levels[0].material == &base);
            CHECK(job.levels[1].material == &mip);
        }
        return true;
    };
    queue.TickFrame(upload);
    REQUIRE(order == std::vector<u32>{2});
    base.state = DecodeState::Decoded;
    queue.Enqueue(3, 0, &mip, {});
    queue.TickFrame(upload);
    REQUIRE(order == std::vector<u32>{2, 1});
    REQUIRE(queue.Size() == 1);
    queue.TickFrame(upload);
    CHECK(order == std::vector<u32>{2, 1, 3});

    mip.state = DecodeState::Pending;
    queue.Enqueue(1, 0, &base, {});
    queue.Enqueue(1, 1, &mip, {});
    queue.TickFrame(upload);
    REQUIRE(queue.Size() == 1);
    mip.state = DecodeState::Failed;
    queue.TickFrame(upload);
    CHECK(queue.Size() == 0);
    CHECK(order.size() == 3);
}

TEST_CASE("Repeated texture pack writes preserve queue order and replace stale work", "[video_core]") {
    using namespace VideoCore;
    Frontend::ImageInterface codec;
    CustomTexture map{codec};
    map.data.resize(2048 * 2048 * 4);
    Material texture{}, stale{};
    texture.textures[0] = &map;
    texture.state = DecodeState::Decoded;
    CustomTextureQueue queue;
    std::array<unsigned, 2> calls{};
    for (u32 tick = 0; tick < 300; ++tick) {
        for (u32 slot : {0u, 1u}) {
            queue.Enqueue(slot, 0, &stale, {});
            queue.Enqueue(slot, 0, &texture, SurfaceInterval{tick, tick + 1});
        }
        queue.TickFrame([&](const CustomUpload& job) {
            CHECK(job.levels[0].material == &texture);
            CHECK(job.levels[0].interval.lower() == tick);
            ++calls.at(job.slot);
            return true;
        });
        REQUIRE(queue.Size() == 1);
    }
    CHECK(calls == std::array<unsigned, 2>{150, 150});
}

TEST_CASE("Texture pack jobs expire on overflow, unregister and reset", "[video_core]") {
    using namespace VideoCore;
    constexpr auto capacity = TextureUploadPolicy::Thresholds::MAX_PENDING_SURFACES;
    Material texture{};
    texture.state = DecodeState::Decoded;
    CustomTextureQueue queue;
    for (u32 i = 0; i <= capacity; ++i)
        queue.Enqueue(i, 0, &texture, {});
    REQUIRE(queue.Size() == capacity);
    queue.Cancel(1);
    queue.Cancel(1);
    REQUIRE(queue.Size() == capacity - 1);
    u32 expected = 2;
    queue.TickFrame([&](const CustomUpload& job) {
        CHECK(job.slot == expected++);
        return false;
    });
    CHECK(expected == 2 + TextureUploadPolicy::Thresholds::PACK_CALLBACKS);
    queue.Reset();
    CHECK(queue.Size() == 0);
    queue.Enqueue(1, 0, &texture, {});
    queue.TickFrame([](const CustomUpload& job) { return job.slot == 1; });
    CHECK(queue.Size() == 0);
}

TEST_CASE("Texture packs cap callbacks and actual transfer bytes independently", "[video_core]") {
    using P = VideoCore::TextureUploadPolicy;
    constexpr auto limit = P::Thresholds::BYTES_PER_SLICE;
    P budget;
    budget.Complete(1, true, 7);
    CHECK_FALSE(budget.CanSubmit(1, 2));
    CHECK(budget.CanSubmit(1));
    budget.Reset();
    REQUIRE(budget.CanSubmit(limit + 1));
    budget.Complete(limit + 1, true);
    CHECK_FALSE(budget.CanSubmit(1));
    budget.Reset();
    budget.Complete(limit, false); // stale guest texture, no transfer
    CHECK(budget.CanSubmit(limit));
    budget.Complete(limit - 1, true);
    CHECK_FALSE(budget.CanSubmit(2));
    CHECK_FALSE(budget.CanSubmit(UINT64_MAX));
    REQUIRE(budget.CanSubmit(1));
    budget.Complete(1, true);
    CHECK_FALSE(budget.CanSubmit(1));
    budget.Reset();
    for (unsigned i = 0; i < P::Thresholds::PACK_CALLBACKS; ++i) {
        REQUIRE(budget.CanSubmit(1));
        budget.Complete(1, false);
    }
    CHECK_FALSE(budget.CanSubmit(1));
}

TEST_CASE("Sprite uploads validate the full draw before slicing missing cells",
          "[video_core][scaling]") {
    using P = VideoCore::CnnAtlasPolicy;
    using A = P::Action;
    const P::Key key{123, 1024, 1024, 9, 5};
    const P::Cell lower{0, 0, 1024, 512}, upper{0, 512, 1024, 1024};
    const std::array both{lower, lower, upper};
    const std::array conflict{lower, upper, P::Cell{0, 600, 16, 640}};
    CHECK(lower.UploadBytes() == VideoCore::TextureUploadPolicy::Thresholds::BYTES_PER_SLICE);
    P policy;
    CHECK(policy.Lookup(key, both, 0, false).action == A::Skip);
    CHECK(policy.Lookup(key, conflict, 1, false).action == A::Skip);
    auto r = policy.Lookup(key, both, 1, false);
    REQUIRE(r.action == A::Generate);
    REQUIRE(r.missing.size == 1);
    CHECK(r.missing.cells[0] == lower);
    policy.Commit(key, r, 2);
    CHECK(policy.Lookup(key, both, 2, true).action == A::Skip);
    CHECK(policy.Lookup(key, std::array{lower}, 2, true).action == A::Bind);
    auto next = policy.Lookup(key, both, 3, false);
    REQUIRE(next.action == A::Generate);
    REQUIRE(next.missing.size == 1);
    CHECK(next.missing.cells[0] == upper);
    CHECK(next.slot == r.slot);
    policy.Commit(key, next, 4);
    CHECK(policy.Lookup(key, both, 4, true).action == A::Bind);
    policy.Reset();
    CHECK_FALSE(policy.Matches(r.slot, key));
    const std::array whole{P::Cell{0, 0, 1024, 1024}};
    CHECK(policy.Lookup(key, whole, 5, false).action == A::Skip);
    r = policy.Lookup(key, whole, 6, false);
    REQUIRE(r.action == A::Generate);
    REQUIRE(r.missing.size == 1);
    CHECK(r.missing.cells[0].UploadBytes() == key.Bytes());
}

TEST_CASE("Cached CNN sprites require identical pixels and isolated atlas cells",
          "[video_core][scaling]") {
    using P = VideoCore::CnnAtlasPolicy;
    using A = P::Action;
    P policy;
    using Stage = Pica::TexturingRegs::TevStageConfig;
    std::array<Stage, 2> stages{};
    stages[0].alpha_source1.Assign(Stage::Source::Texture0);
    stages[1].alpha_source1.Assign(Stage::Source::Previous);
    CHECK(P::UsesCoverage(stages));
    stages[1].alpha_source1.Assign(Stage::Source::PrimaryColor);
    CHECK_FALSE(P::UsesCoverage(stages));
    stages[1].alpha_source2.Assign(Stage::Source::Previous);
    stages[1].alpha_op.Assign(Stage::Operation::Modulate);
    CHECK(P::UsesCoverage(stages));
    stages[0].alpha_modifier1.Assign(Stage::AlphaModifier::SourceRed);
    CHECK_FALSE(P::UsesCoverage(stages));
    CHECK(P::Eligible(false, 1, 1));
    CHECK_FALSE(P::Eligible(true, 1, 1));
    CHECK_FALSE(P::Eligible(false, 1, 2));
    const P::Key key{123, 128, 128, 9, static_cast<u8>(Vulkan::UiHd::Sprite::ACNet)};
    const P::Cell left{0, 0, 32, 32}, right{32, 0, 64, 32};
    const std::array first{left, left};
    const std::array both{left, right};
    const std::array overlap{P::Cell{8, 8, 40, 24}};
    const std::array outside{P::Cell{0, 0, 129, 32}};
    CHECK(policy.Lookup(key, first, 0, false).action == A::Skip);
    CHECK(policy.Lookup(key, first, 0, false).action == A::Skip);
    CHECK(policy.Lookup(key, first, 1, true).action == A::Skip);
    auto request = policy.Lookup(key, first, 1, false);
    REQUIRE(request.action == A::Generate);
    CHECK(request.missing.size == 1);
    policy.Commit(key, request, 2);
    CHECK(policy.Lookup(key, first, 3, true).action == A::Bind);
    CHECK(policy.Lookup(key, both, 3, true).action == A::Skip);
    CHECK(policy.Lookup(key, overlap, 3, false).action == A::Skip);
    CHECK(policy.Lookup(key, outside, 3, false).action == A::Skip);
    request = policy.Lookup(key, both, 4, false);
    REQUIRE(request.action == A::Generate);
    REQUIRE(request.missing.size == 1);
    CHECK(request.missing.cells[0] == right);
    policy.Commit(key, request, 5);
    CHECK(policy.Lookup(key, both, 6, false).action == A::Bind);
    auto changed = key;
    changed.straight_alpha = true;
    CHECK(policy.Lookup(changed, both, 6, false).action == A::Skip);
    changed = key;
    changed.mode = static_cast<u8>(Vulkan::UiHd::Sprite::CuNNy);
    CHECK(policy.Lookup(changed, both, 6, false).action == A::Skip);
    changed = key;
    changed.hash++;
    CHECK(policy.Lookup(changed, both, 6, false).action == A::Skip);
    policy.Defer(6);
    CHECK(policy.Lookup(changed, both, 7, false).action == A::Skip);
    CHECK(policy.Lookup(key, both, 7, false).action == A::Bind);
    CHECK(policy.Lookup(changed, both, 6 + P::T::RETRY_FRAMES, false).action == A::Generate);
    unsigned retired{};
    policy.Expire(6 + P::T::KEEP_FRAMES, [&](unsigned) { ++retired; });
    CHECK(retired == 0);
    policy.Expire(7 + P::T::KEEP_FRAMES, [&](unsigned) { ++retired; });
    CHECK(retired == 1);
    CHECK_FALSE(policy.Matches(request.slot, key));
    policy.Reset();
    CHECK(policy.Lookup(key, first, 0, false).action == A::Skip);
}

TEST_CASE("CNN cache bounds memory and protects recently used pages", "[video_core][scaling]") {
    using P = VideoCore::CnnAtlasPolicy;
    using A = P::Action;
    P policy;
    const std::array cells{P::Cell{0, 0, 16, 16}};
    auto add = [&](P::Key key, unsigned frame) {
        CHECK(policy.Lookup(key, cells, frame, false).action == A::Skip);
        const auto req = policy.Lookup(key, cells, frame + 1, false);
        if (req.action == A::Generate)
            policy.Commit(key, req, frame + 1);
        return req;
    };
    auto key = [](unsigned i, unsigned w = 64) { return P::Key{i, w, w, 9, static_cast<u8>(Vulkan::UiHd::Sprite::ACNet)}; };
    REQUIRE(add(key(1, 1024), 0).action == A::Generate);
    REQUIRE(add(key(2, 1024), 2).action == A::Generate);
    CHECK(add(key(3), 4).action == A::Skip);
    policy.Reset();
    for (unsigned i = 1; i <= P::T::PAGES; ++i)
        REQUIRE(add(key(i), 2 * i).action == A::Generate);
    CHECK(add(key(99), 2 * P::T::PAGES + 2).action == A::Skip);
    const unsigned now = 2 * P::T::KEEP_FRAMES;
    CHECK(policy.Lookup(key(1), cells, now, false).action == A::Bind);
    REQUIRE(add(key(99), now).action == A::Generate);
    CHECK(policy.Matches(0, key(1)));
    CHECK(policy.Matches(1, key(99)));
}

TEST_CASE("Pretrained sprite networks preserve colour and coverage", "[video_core][scaling]") {
    using namespace VideoCore::Cnn;
    std::array<u8, 12> icon{12, 98, 205, 255, 12, 98, 205, 255, 255, 0, 0, 0};
    for (auto model : {Model::ACNet, Model::CuNNy}) {
        CHECK(Upscale(model, icon, 1, 1).empty());
        const auto pixels = Upscale(model, icon, 3, 1);
        REQUIRE(pixels.size() == 48);
        for (unsigned i = 0; i < 48; i += 4) {
            CHECK(pixels[i] == 12);
            CHECK(pixels[i + 1] == 98);
            CHECK(pixels[i + 2] == 205);
        }
        CHECK(pixels[3] == 255);
        CHECK(pixels[23] == 0);
        const auto independent = Upscale(model, icon, 3, 1, false);
        REQUIRE(independent.size() == 48);
        CHECK(independent[20] == 255);
        CHECK(independent[21] == 0);
        CHECK(independent[23] == 0);
        const std::array<u8, 4> invisible{30, 47, 99, 0};
        CHECK(Upscale(model, invisible, 1, 1, false).front() == 30);
        CHECK(Upscale(model, invisible, 1, 1, true).front() == 0);

        // Independently evaluated from the original models in row-major 2x phase order.
        constexpr std::array<u8, 16> input{
            16, 16, 16, 255, 210, 210, 210, 255, 80, 80, 80, 255, 127, 127, 127, 255};
        constexpr std::array<int, 16> acnet{
            0, 52, 168, 255, 0, 38, 131, 237, 39, 48, 91, 175, 125, 116, 109, 152};
        constexpr std::array<int, 16> cunny{
            6, 68, 171, 240, 59, 101, 157, 215, 53, 107, 135, 156, 55, 122, 118, 118};
        const auto& expected = model == Model::ACNet ? acnet : cunny;
        const auto actual = Upscale(model, input, 2, 2);
        REQUIRE(actual.size() == 64);
        for (unsigned i = 0; i < expected.size(); ++i) {
            CHECK(std::abs(actual[i * 4] - expected[i]) <= 1);
            CHECK(actual[i * 4 + 3] == 255);
        }
    }
}

TEST_CASE("Smart 2D classifies each cell independently", "[video_core][scaling]") {
    using P = VideoCore::SpriteContentPolicy;
    using R = P::Route;
    std::vector<u8> cell(8 * 8 * 4, 255);
    CHECK(P::Classify(cell, 8, 8, true) == R::Lines);
    for (unsigned i = 0; i < 64; ++i)
        cell[i * 4] = i % 8 < 4 ? 0 : 255;
    CHECK(P::Classify(cell, 8, 8, true) == R::PixelArt);
    cell[3] = 128;
    CHECK(P::Classify(cell, 8, 8, true) == R::Lines);
    cell[3] = 0;
    CHECK(P::Classify(cell, 8, 8, true) == R::PixelArt);
    CHECK(P::Classify(cell, 8, 8, false) == R::Lines);
    for (unsigned i = 0; i < 64; ++i) {
        cell[i * 4] = static_cast<u8>(i);
        cell[i * 4 + 3] = 0;
    }
    CHECK(P::Classify(cell, 8, 8, true) == R::Lines);
    CHECK(P::Classify(cell, 8, 8, false) == R::Shaded);
    for (unsigned i = 0; i < 64; ++i)
        cell[i * 4 + 3] = 255;
    CHECK(P::Classify(cell, 8, 8, true) == R::Shaded);
    for (unsigned i = 0; i < 64; ++i)
        cell[i * 4] = static_cast<u8>(i % 8);
    CHECK(P::Classify(cell, 8, 8, true) == R::PixelArt);
    std::vector<u8> wide(4 * (P::Thresholds::ICON_SIDE + 1), 255);
    wide[0] = 0;
    CHECK(P::Classify(wide, P::Thresholds::ICON_SIDE + 1, 1, true) == R::Lines);
}

TEST_CASE("Smart Scale2x respects corners, alpha and isolated cell edges", "[video_core][scaling]") {
    using P = VideoCore::SpriteContentPolicy;
    std::vector<u8> pixels(3 * 3 * 4, 255);
    pixels[4] = pixels[12] = 0;
    auto result = P::Scale2x(pixels, 3, 3);
    REQUIRE(result.size() == 6 * 6 * 4);
    CHECK(result[(2 * 6 + 2) * 4] == 0);
    CHECK(result[(2 * 6 + 3) * 4] == 255);
    CHECK(result[(3 * 6 + 2) * 4] == 255);
    pixels[7] = pixels[15] = 0;
    result = P::Scale2x(pixels, 3, 3);
    CHECK(result[(2 * 6 + 2) * 4] == 255);
    CHECK(result[(2 * 6 + 2) * 4 + 3] == 255);
    CHECK(result[(1 * 6 + 2) * 4 + 3] == 0);
    const std::array<u8, 4> one{5, 10, 30, 255};
    result = P::Scale2x(one, 1, 1);
    REQUIRE(result.size() == 16);
    for (unsigned i = 0; i < 16; ++i)
        CHECK(result[i] == one[i % 4]);
}

TEST_CASE("Only GP sampling enables independent enhancements", "[video_core][scaling]") {
    using P = VideoCore::EnhancementPolicy;
    using S = P::Sprite;
    for (int sampler : {-1, 0, 1, 2, 3, 4, 6}) {
        const auto result = P::Resolve({.sampling = sampler, .isolate = false}, true);
        CHECK(result.sampler == (sampler >= 0 && sampler <= 4 ? sampler : 0));
        CHECK_FALSE(result.mode.enabled);
        CHECK_FALSE(result.mode.Active());
        CHECK(result.mode.isolate);
    }
    P::Preferences p{.sampling = P::GP};
    CHECK(P::Resolve(p, false).sampler == 0);
    CHECK_FALSE(P::Resolve(p, false).mode.enabled);
    CHECK(P::Resolve(p, true).sampler == 3);
    CHECK(P::Resolve(p, true).mode.font == 7);
    CHECK(P::Resolve(p, true).mode.sprite == S::Auto);
    p.font = 0;
    p.isolate = false;
    p.base = 0;
    CHECK(P::Resolve(p, true).sampler == 0);
    CHECK_FALSE(P::Resolve(p, true).mode.isolate);
    CHECK(P::Resolve(p, true).mode.UsesAtlas());
    p.base = 1;
    CHECK(P::Resolve(p, true).sampler == 3);
    p.ai = 2;
    CHECK(P::Resolve(p, true).mode.sprite == S::ACNet);
    p.ai = 3;
    CHECK(P::Resolve(p, true).mode.sprite == S::CuNNy);
    p.ai = 0;
    CHECK(P::Resolve(p, true).mode.sprite == S::Edge);
    CHECK_FALSE(P::Resolve(p, true).mode.UsesAtlas());
    p.ai = 1;
    p.sprites = 3;
    CHECK(P::Resolve(p, true).mode.sprite == S::Pixel);
    CHECK(P::Resolve(p, true).mode.UsesAtlas());
    p.sprites = 4;
    CHECK(P::Resolve(p, true).mode.sprite == S::Ravu);
    p.sprites = 0;
    CHECK_FALSE(P::Resolve(p, true).mode.Active());
    p.font = 2;
    CHECK(P::Resolve(p, true).mode.font == Vulkan::UiHd::Adaptive);
    p.font = 1;
    CHECK(P::Resolve(p, true).mode.font == Vulkan::UiHd::Adaptive);
    CHECK_FALSE(P::Resolve(p, true).mode.Sprites());
}

TEST_CASE("Legacy GP presets keep inactive choices dormant", "[video_core][scaling]") {
    using P = VideoCore::EnhancementPolicy;
    const auto global = P::Legacy({}, 0, true, 0, true);
    CHECK(global.sampling == P::GP);
    CHECK(global.base == 3);
    CHECK(P::Legacy(global, 0, false, 0, false).sampling == 0);
    CHECK(P::Legacy({}, 1, true, 0, false).sampling == 1);
    CHECK(P::Legacy({}, 4, true, 0, false).base == 4);
    for (int level = 1; level <= 6; ++level) {
        const auto p = P::Legacy({}, 0, false, level, false);
        CHECK(p.sampling == P::GP);
        CHECK(p.base == 0);
        CHECK(p.font == (level < 3 ? 1 : 3));
        CHECK(p.sprites == (level < 3 ? 0 : level == 3 ? 2 : level == 4 ? 4 : 1));
        CHECK(p.ai == (level >= 5 ? level - 3 : 0));
        CHECK(P::Legacy({}, 2, false, level, true).sampling == 2);
        CHECK(P::Legacy({}, 1, false, level, false).sampling == 1);
    }
}

TEST_CASE("Clamping a translucent draw does not prove sprite geometry", "[video_core][scaling]") {
    using namespace Vulkan::UiHd;
    // A translucent triangle can have the exact same texture, depth and blend
    // state as a UI quad. The rectangle proof must make the difference.
    Draw color{256, 256, 16, 16, true, true, false, true, true, true, true};
    auto intensity = color;
    intensity.alpha_mask = true;
    intensity.color_with_alpha = false;
    for (auto draw : {color, intensity}) {
        for (bool clamp : {false, true}) {
            draw.clamped = clamp;
            CHECK_FALSE(Eligible(draw));
            CHECK(Select(6, draw) == 0);
            CHECK(Select(6, draw, true) == (clamp ? 6 : Adaptive));
            auto masked = draw;
            masked.flat = false;
            CHECK_FALSE(Eligible(masked, true));
        }
    }
    auto glyph = intensity;
    glyph.alpha_only = true;
    CHECK_FALSE(VideoCore::SpritePolicy::SharpenText(intensity));
    CHECK_FALSE(VideoCore::SpritePolicy::SharpenText(color));
    CHECK(VideoCore::SpritePolicy::SharpenText(glyph));
    // A pending or unmatched redraw must sample the same original as Sharpen.
    CHECK(Select(7, glyph) == Adaptive);
    CHECK(Select(2, glyph) == Adaptive);
    glyph.width = 128;
    CHECK(Select(7, glyph) == Adaptive);
    glyph.clamped = false;
    CHECK_FALSE(VideoCore::SpritePolicy::SharpenText(glyph));
    CHECK(Select(7, glyph) == 0);
    CHECK(Select(7, glyph, true) == Adaptive);
    glyph.clamped = true;
    glyph.flat = false;
    CHECK_FALSE(Eligible(glyph, true));
}

TEST_CASE("Flat sprites and glyph atlas sampling", "[video_core][scaling]") {
    using Policy = VideoCore::SpritePolicy;
    using namespace Vulkan::UiHd;
    CHECK(Policy::SmoothBaseEdges(true, true));
    CHECK_FALSE(Policy::SmoothBaseEdges(false, true));
    CHECK_FALSE(Policy::SmoothBaseEdges(true, false));
    CHECK(Policy::FlatDepth(false, false, false, false));
    CHECK(Policy::FlatDepth(false, true, true, false));
    CHECK_FALSE(Policy::FlatDepth(false, true, false, false));
    CHECK_FALSE(Policy::FlatDepth(true, true, true, false));
    CHECK_FALSE(Policy::FlatDepth(true, false, false, false));
    CHECK_FALSE(Policy::FlatDepth(false, false, false, true));
    CHECK_FALSE(Policy::FlatDepth(false, true, true, true));
    CHECK(Policy::OverlayCandidate(true, false, true, false, false));
    CHECK(Policy::OverlayCandidate(true, false, false, true, false));
    CHECK_FALSE(Policy::OverlayCandidate(true, true, false, false, false));
    CHECK_FALSE(Policy::OverlayCandidate(true, false, true, true, false));
    CHECK_FALSE(Policy::OverlayCandidate(true, false, false, false, true));
    CHECK_FALSE(Policy::OverlayCandidate(false, false, true, false, false));
    Draw overlay{256, 64, 32, 32, true, true, false, true, true, false, true};
    CHECK(Policy::SampleBatch(overlay, true, false, false, false));
    CHECK_FALSE(Policy::SampleBatch(overlay, false, false, false, false));
    CHECK_FALSE(Policy::SampleBatch(overlay, true, true, false, false));
    CHECK(Policy::SampleBatch(overlay, true, true, false, true));
    auto panel = overlay;
    panel.flat = true;
    CHECK(Policy::SampleBatch(panel, true, true, false, false));
    panel.single_plain_texture = false;
    CHECK_FALSE(Policy::SampleBatch(panel, true, false, false, true));
    CHECK_FALSE(Policy::SampleBatch(overlay, true, false, true, false));
    CHECK_FALSE(Eligible(overlay, true));
    overlay.overlay_candidate = true;
    CHECK_FALSE(Eligible(overlay));
    CHECK(Eligible(overlay, true));
    overlay.original = false;
    CHECK_FALSE(Policy::SampleBatch(overlay, true, false, false, false));
    CHECK_FALSE(Eligible(overlay, true));
    CHECK(Policy::BoundAsSprite(false, false, false, true));
    CHECK_FALSE(Policy::BoundAsSprite(false, false, true, true));
    CHECK(Policy::BoundAsSprite(true, false, false));
    CHECK(Policy::BoundAsSprite(false, true, false));
    CHECK_FALSE(Policy::BoundAsSprite(false, false, false));
    CHECK_FALSE(Policy::BoundAsSprite(true, true, true));
}

TEST_CASE("HD sprites use geometry to distinguish an atlas from tiling", "[video_core][scaling]") {
    using namespace Vulkan::UiHd;
    Draw sheet{512, 512, 16, 16, true, false, false, true, true, true, true};
    CHECK(Select(7, sheet) == 0);
    CHECK(Select(7, sheet, true) == Adaptive);
    CHECK(Select(0, sheet, true) == 0);
    sheet.clamped = true;
    sheet.width = 1024;
    CHECK(Select(7, sheet) == 0);
    CHECK(Select(7, sheet, true) == Adaptive);
    sheet.width++;
    CHECK(Select(7, sheet, true) == 0);
    sheet.width = 512;
    sheet.clamped = false;
    sheet.alpha_only = sheet.alpha_mask = true;
    sheet.color_with_alpha = false;
    CHECK(Select(7, sheet, true) == Adaptive);
    for (auto flag : {&Draw::single_plain_texture, &Draw::source_over, &Draw::flat, &Draw::original}) {
        auto invalid = sheet;
        invalid.*flag = false;
        CHECK(Select(7, invalid, true) == 0);
    }
    sheet.scale_x_eighths = 8;
    CHECK(Select(7, sheet, true) == 0);
    using P = VideoCore::SpritePolicy;
    CHECK_FALSE(P::MagnifiesAtlas(16, 16, 4));
    CHECK_FALSE(P::MagnifiesAtlas(32, 32, 4));
    CHECK(P::MagnifiesAtlas(32, 40, 4));
    CHECK(P::MagnifiesAtlas(48, 48, 4));
}

TEST_CASE("Batched UI validates each emitted quad, including rotated glyphs", "[video_core][scaling]") {
    using namespace VideoCore::Sampling;
    const Vertex a{.5999994f, -.96f, -.9f, 1, 384, 184};
    const Vertex b{.6f, .96f, -.9f, 1, 0, 184};
    const Vertex c{-.40000057f, -.9599998f, -.9f, 1, 384, 64};
    const Vertex d{-.4f, .96000016f, -.9f, 1, 0, 64};
    std::array vertices{a, b, c, b, d, c, a, b, c, b, d, c};
    for (std::size_t i = 6; i < vertices.size(); ++i) {
        vertices[i].u += .5f;
        vertices[i].v += 24.5f;
    }
    const auto valid = [&](std::size_t count) {
        return IsSpriteBatch(
            count, 512, 512, [&](std::size_t i) { return vertices[i % 12]; },
            [](std::size_t start, float x0, float y0, float x1, float y1) {
                const bool second = (start % 12) != 0;
                CHECK(x0 == 0);
                CHECK(y0 == (second ? 88 : 64));
                CHECK(x1 == (second ? 384 : 383));
                CHECK(y1 == (second ? 208 : 183));
            });
    };
    CHECK(valid(6));
    CHECK(valid(12));
    CHECK(valid(270));
    for (std::size_t i = 0; i < 6; ++i)
        vertices[i].v += vertices[i].v == 64.f ? -.0001f : .0001f;
    CHECK(valid(12));
    CHECK_FALSE(valid(0));
    CHECK_FALSE(valid(9));
    constexpr auto limit = VideoCore::SpritePolicy::Thresholds::MAX_BATCH_VERTICES;
    CHECK(valid(limit));
    CHECK_FALSE(valid(limit + 6));
    for (auto member : {&Vertex::x, &Vertex::y, &Vertex::w, &Vertex::z, &Vertex::u, &Vertex::v}) {
        const auto saved = vertices[10];
        vertices[10].*member += .25f;
        CHECK_FALSE(valid(12));
        vertices[10] = saved;
    }
    for (std::size_t i = 6; i < vertices.size(); ++i)
        vertices[i].u += 512;
    CHECK_FALSE(valid(12));
    CHECK(valid(6));
}

TEST_CASE("Atlas bounds require two triangles mapping one rectangle", "[video_core]") {
    using namespace VideoCore::Sampling;
    const Vertex a{0, 0, 0, 1, 8, 0}, b{1, 0, 0, 1, 8, 32};
    const Vertex c{0, 1, 0, 1, 24, 0}, d{1, 1, 0, 1, 24, 32};
    std::array<Vertex, 6> quad{a, b, c, d};
    CHECK(IsSprite(quad, 4, false, 8, 0, 24, 32));
    CHECK_FALSE(IsSprite(quad, 4, true, 8, 0, 24, 32));
    CHECK(IsSprite({a, b, d, c}, 4, true, 8, 0, 24, 32));
    CHECK(IsSprite({a, c, b, b, c, d}, 6, false, 8, 0, 24, 32));
    CHECK_FALSE(IsSprite({a, b, c, a, b, d}, 6, false, 8, 0, 24, 32));
    CHECK_FALSE(IsSprite({a, b, c, a, a, d}, 6, false, 8, 0, 24, 32));
    CHECK_FALSE(IsSprite(quad, 4, false, 8.5f, 0, 24, 32));
    auto centered = quad;
    for (auto& p : centered)
        p.u += p.u == 8 ? .5f : -.5f;
    CHECK(IsSprite(centered, 4, false, 8.5f, 0, 23.5f, 32));
    CHECK(VideoCore::Sampling::CellStart(8.5f) == 8.f);
    CHECK(VideoCore::Sampling::CellEnd(23.5f) == 24.f);
    quad[3].w = 2;
    CHECK_FALSE(IsSprite(quad, 4, false, 8, 0, 24, 32));
    quad[3] = d;
    quad[3].x = 2;
    CHECK_FALSE(IsSprite(quad, 4, false, 8, 0, 24, 32));
    quad[3] = d;
    std::swap(quad[1].u, quad[3].u);
    CHECK_FALSE(IsSprite(quad, 4, false, 8, 0, 24, 32));
}

TEST_CASE("MultiUnitFilterDetector identifies blur taps and bloom pyramid combines",
          "[video_core]") {
    using VideoCore::MultiUnitFilterDetector;
    auto make_quad = [](PAddr addr, u32 w, u32 h, f32 u0, f32 v0, f32 u1, f32 v1,
                        bool linear = true) {
        MultiUnitFilterDetector::UnitInfo u{};
        u.enabled = true;
        u.is_2d = true;
        u.linear_filter = linear;
        u.addr = addr;
        u.width = w;
        u.height = h;
        u.format = 0;
        u.tx = {u0, u1, u0, u1, u0, u1};
        u.ty = {v0, v0, v1, v0, v1, v1};
        return u;
    };

    SECTION("Axis-aligned and rotated/diagonal multi-tap blur draws match") {
        MultiUnitFilterDetector::Draw axis{};
        axis.count = 6;
        axis.units[0] = make_quad(0x18422000, 32, 64, 0.f, 0.f, 32.f, 64.f);
        axis.units[1] = make_quad(0x18422000, 32, 64, 1.f, 0.f, 33.f, 64.f);
        CHECK(MultiUnitFilterDetector::DetectUnits(axis) == 0b011u);

        MultiUnitFilterDetector::Draw diag1{};
        diag1.count = 6;
        diag1.units[0] = make_quad(0x18422000, 16, 32, 0.f, 0.f, 15.f, 25.f);
        diag1.units[1] = make_quad(0x18422000, 16, 32, 0.5f, -1.5f, 15.5f, 23.5f);
        diag1.units[2] = make_quad(0x18422000, 16, 32, -0.5f, 1.5f, 14.5f, 26.5f);
        CHECK(MultiUnitFilterDetector::DetectUnits(diag1) == 0b111u);

        MultiUnitFilterDetector::Draw diag2{};
        diag2.count = 6;
        diag2.units[0] = make_quad(0x18422000, 16, 32, 1.5f, 0.5f, 16.5f, 25.5f);
        diag2.units[1] = make_quad(0x18422000, 16, 32, -1.5f, -0.5f, 13.5f, 24.5f);
        CHECK(MultiUnitFilterDetector::DetectUnits(diag2) == 0b011u);
    }

    SECTION("Multi-level bloom pyramid atlas combine matches (Fire Emblem draw 156)") {
        MultiUnitFilterDetector::Draw pyramid{};
        pyramid.count = 6;
        pyramid.units[0] = make_quad(0x18412000, 128, 128, 0.f, 0.f, 60.f, 100.f);
        pyramid.units[1] = make_quad(0x18412000, 128, 128, 64.f, 0.f, 94.f, 50.f);
        pyramid.units[2] = make_quad(0x18412000, 128, 128, 96.f, 0.f, 111.f, 25.f);
        CHECK(MultiUnitFilterDetector::DetectUnits(pyramid) == 0b111u);
    }

    SECTION("Rejection guards exclude unrelated multi-unit draws") {
        MultiUnitFilterDetector::Draw nearest{};
        nearest.count = 6;
        nearest.units[0] = make_quad(0x18412000, 128, 128, 0.f, 0.f, 60.f, 100.f, false);
        nearest.units[1] = make_quad(0x18412000, 128, 128, 64.f, 0.f, 94.f, 50.f, false);
        CHECK(MultiUnitFilterDetector::DetectUnits(nearest) == 0u);

        MultiUnitFilterDetector::Draw far_apart{};
        far_apart.count = 6;
        far_apart.units[0] = make_quad(0x18412000, 128, 128, 0.f, 0.f, 32.f, 32.f);
        far_apart.units[1] = make_quad(0x18412000, 128, 128, 32.f, 0.f, 64.f, 32.f);
        CHECK(MultiUnitFilterDetector::DetectUnits(far_apart) == 0u);

        MultiUnitFilterDetector::Draw full_scene{};
        full_scene.count = 6;
        full_scene.units[0] = make_quad(0x18368000, 256, 512, 0.f, 0.f, 240.f, 400.f);
        full_scene.units[1] = make_quad(0x18368000, 256, 512, 1.f, 0.f, 241.f, 400.f);
        CHECK(MultiUnitFilterDetector::DetectUnits(full_scene) == 0u);

        MultiUnitFilterDetector::Draw diff_addr{};
        diff_addr.count = 6;
        diff_addr.units[0] = make_quad(0x18412000, 128, 128, 0.f, 0.f, 60.f, 100.f);
        diff_addr.units[1] = make_quad(0x18422000, 128, 128, 64.f, 0.f, 94.f, 50.f);
        CHECK(MultiUnitFilterDetector::CandidateUnits(diff_addr) == 0u);
        CHECK(MultiUnitFilterDetector::DetectUnits(diff_addr) == 0u);

        MultiUnitFilterDetector::Draw skewed{};
        skewed.count = 6;
        skewed.units[0] = make_quad(0x18412000, 128, 128, 0.f, 0.f, 60.f, 100.f);
        skewed.units[1] = make_quad(0x18412000, 128, 128, 64.f, 0.f, 94.f, 100.f);
        CHECK(MultiUnitFilterDetector::CandidateUnits(skewed) == 0b011u);
        CHECK(MultiUnitFilterDetector::DetectUnits(skewed) == 0u);
    }
}

TEST_CASE("TexelSteppedPolicy tracks small filter targets, expires, evicts LRU, and opts out on depth",
          "[video_core]") {
    using VideoCore::TexelSteppedPolicy;
    TexelSteppedPolicy policy;

    auto make_copy_req = [](PAddr addr, u32 w, u32 h, u64 frame) {
        return TexelSteppedPolicy::TextureCopyRequest{
            .dst_addr = addr,
            .dst_width = w,
            .dst_height = h,
            .src_is_native = false,
            .dst_is_tiled = true,
            .dst_levels = 1,
            .output_gap = 0,
            .frame = frame,
        };
    };

    SECTION("Positive tracking, texture copy downscale decision, and rejection guards") {
        CHECK(policy.Empty());
        CHECK(policy.NoteBuffer(0x18412000, 128, 128, 10));
        // Refreshing an existing entry updates timestamp without claiming a new insertion.
        CHECK_FALSE(policy.NoteBuffer(0x18412000, 128, 128, 12));
        CHECK(policy.Count() == 1);
        CHECK(policy.IsTracked(0x18412000, 128, 128, 12));

        const auto valid = make_copy_req(0x18412000, 128, 128, 12);
        CHECK(policy.ShouldDownscaleTextureCopy(valid));

        auto native_src = valid;
        native_src.src_is_native = true;
        CHECK_FALSE(policy.ShouldDownscaleTextureCopy(native_src));

        auto linear_dst = valid;
        linear_dst.dst_is_tiled = false;
        CHECK_FALSE(policy.ShouldDownscaleTextureCopy(linear_dst));

        auto multi_level = valid;
        multi_level.dst_levels = 2;
        CHECK_FALSE(policy.ShouldDownscaleTextureCopy(multi_level));

        auto gapped = valid;
        gapped.output_gap = 64;
        CHECK_FALSE(policy.ShouldDownscaleTextureCopy(gapped));

        // Oversized or degenerate buffers are never accepted.
        CHECK_FALSE(policy.NoteBuffer(0x18000000, 240, 400, 12));
        CHECK_FALSE(policy.NoteBuffer(0x18420000, 0, 128, 12));
        CHECK_FALSE(policy.NoteBuffer(0, 128, 128, 12));
        CHECK(policy.Count() == 1);
    }

    SECTION("Depth opt-out disables downscaling until evicted or reset") {
        CHECK(policy.NoteBuffer(0x18412000, 128, 128, 10));
        CHECK(policy.ShouldDownscaleTextureCopy(make_copy_req(0x18412000, 128, 128, 10)));

        policy.NoteDepthUse(0x18412000, 128, 128, 11);
        CHECK_FALSE(policy.IsTracked(0x18412000, 128, 128, 11));
        CHECK_FALSE(policy.ShouldDownscaleTextureCopy(make_copy_req(0x18412000, 128, 128, 11)));

        // Re-observing a filter draw does not undo the depth opt-out on the same entry.
        CHECK_FALSE(policy.NoteBuffer(0x18412000, 128, 128, 12));
        CHECK_FALSE(policy.IsTracked(0x18412000, 128, 128, 12));
    }

    SECTION("VBlank expiry, LRU eviction at capacity, and Reset") {
        constexpr u64 ttl = TexelSteppedPolicy::Thresholds::BUFFER_MEMORY_VBLANKS;
        CHECK(policy.NoteBuffer(0x18412000, 128, 128, 100));
        CHECK(policy.IsTracked(0x18412000, 128, 128, 100 + ttl));
        CHECK_FALSE(policy.IsTracked(0x18412000, 128, 128, 100 + ttl + 1));

        policy.Reset();
        CHECK(policy.Empty());
        CHECK_FALSE(policy.IsTracked(0x18412000, 128, 128, 100));

        // Fill past MAX_TRACKED_BUFFERS and confirm oldest-seen entry is evicted.
        constexpr std::size_t cap = TexelSteppedPolicy::Thresholds::MAX_TRACKED_BUFFERS;
        for (std::size_t i = 0; i < cap; ++i) {
            CHECK(policy.NoteBuffer(static_cast<PAddr>(0x18400000 + i * 0x1000), 64, 64, 10 + i));
        }
        CHECK(policy.Count() == cap);
        // Refresh entry 0 so entry 1 becomes the least recently seen.
        CHECK_FALSE(policy.NoteBuffer(0x18400000, 64, 64, 10 + cap));
        CHECK(policy.NoteBuffer(0x18500000, 64, 64, 11 + cap));
        CHECK(policy.Count() == cap);
        CHECK(policy.IsTracked(0x18400000, 64, 64, 11 + cap));
        CHECK_FALSE(policy.IsTracked(0x18401000, 64, 64, 11 + cap));
        CHECK(policy.IsTracked(0x18500000, 64, 64, 11 + cap));
    }
}

TEST_CASE("VulkanMemoryBudgetPolicy tiers and zero impact on >=8 GiB devices", "[video_core]") {
    using Policy = Vulkan::VulkanMemoryBudgetPolicy;
    using T = Policy::Thresholds;

    SECTION("Unknown RAM and 8+ GiB devices stay on Standard tier unchanged") {
        for (const u64 ram : {
                 u64{0},
                 T::MID_RAM_MAX_BYTES + 1,
                 u64{7300} << 20,  // Typical Android 8 GB phone usable RAM (~7.1 GiB)
                 u64{8192} << 20,  // 8 GiB
                 u64{12288} << 20, // 12 GiB
                 u64{32768} << 20, // 32 GiB desktop
             }) {
            const auto d = Policy::Evaluate({.total_physical_memory_bytes = ram});
            CHECK(d.tier == Policy::Tier::Standard);
            CHECK(d.upload_buffer_bytes == T::STANDARD_UPLOAD_BUFFER_BYTES);
            CHECK(d.download_buffer_bytes == T::STANDARD_DOWNLOAD_BUFFER_BYTES);
            CHECK(d.stream_buffer_bytes == T::STANDARD_STREAM_BUFFER_BYTES);
            CHECK(d.uniform_buffer_bytes == T::STANDARD_UNIFORM_BUFFER_BYTES);
            CHECK(d.image_memory_block_bytes == T::STANDARD_IMAGE_MEMORY_BLOCK_BYTES);
            CHECK(d.vma_preferred_large_heap_block_bytes == T::STANDARD_VMA_BLOCK_BYTES);
        }
    }

    SECTION("6 GB devices use Mid tier") {
        for (const u64 ram : {
                 T::LOW_RAM_MAX_BYTES + 1,
                 u64{5600} << 20, // Typical Android 6 GB phone usable RAM (~5.5 GiB)
                 T::MID_RAM_MAX_BYTES,
             }) {
            const auto d = Policy::Evaluate({.total_physical_memory_bytes = ram});
            CHECK(d.tier == Policy::Tier::Mid);
            CHECK(d.upload_buffer_bytes == T::MID_UPLOAD_BUFFER_BYTES);
            CHECK(d.download_buffer_bytes == T::STANDARD_DOWNLOAD_BUFFER_BYTES);
            CHECK(d.stream_buffer_bytes == T::MID_STREAM_BUFFER_BYTES);
            CHECK(d.uniform_buffer_bytes == T::STANDARD_UNIFORM_BUFFER_BYTES);
            CHECK(d.image_memory_block_bytes == T::MID_IMAGE_MEMORY_BLOCK_BYTES);
            CHECK(d.vma_preferred_large_heap_block_bytes == T::MID_VMA_BLOCK_BYTES);
        }
    }

    SECTION("3-4 GB devices use Low tier with >=512 MiB upfront savings") {
        for (const u64 ram : {
                 u64{2800} << 20, // 3 GB Android phone usable RAM
                 u64{3700} << 20, // 4 GB Redmi Note 8 usable RAM (Issue #10)
                 u64{4096} << 20, // 4 GiB exact
                 T::LOW_RAM_MAX_BYTES,
             }) {
            const auto d = Policy::Evaluate({.total_physical_memory_bytes = ram});
            CHECK(d.tier == Policy::Tier::Low);
            CHECK(d.upload_buffer_bytes == T::LOW_UPLOAD_BUFFER_BYTES);
            CHECK(d.download_buffer_bytes == T::LOW_DOWNLOAD_BUFFER_BYTES);
            CHECK(d.stream_buffer_bytes == T::LOW_STREAM_BUFFER_BYTES);
            CHECK(d.uniform_buffer_bytes == T::LOW_UNIFORM_BUFFER_BYTES);
            CHECK(d.image_memory_block_bytes == T::LOW_IMAGE_MEMORY_BLOCK_BYTES);
            CHECK(d.vma_preferred_large_heap_block_bytes == T::LOW_VMA_BLOCK_BYTES);
            // Low-tier upload buffer must still fit a full 4096x4096 RGBA8 texture (64 MiB).
            CHECK(d.upload_buffer_bytes >= (64ull << 20));
            // Upfront Vulkan pools + stream buffers must stay well under 160 MiB on 4 GB devices.
            const u64 upfront = d.upload_buffer_bytes + d.download_buffer_bytes +
                                d.stream_buffer_bytes + d.uniform_buffer_bytes +
                                d.image_memory_block_bytes + d.vma_preferred_large_heap_block_bytes;
            CHECK(upfront <= (160ull << 20));
        }
    }

    SECTION("TierName and Reset") {
        Policy policy;
        policy.Reset();
        CHECK(std::string_view{Policy::TierName(Policy::Tier::Low)} == "low");
        CHECK(std::string_view{Policy::TierName(Policy::Tier::Mid)} == "mid");
        CHECK(std::string_view{Policy::TierName(Policy::Tier::Standard)} == "standard");
    }
}

} // namespace

TEST_CASE("A pending full-screen fade cannot expose the previous scene", "[video_core][vulkan]") {
    using Policy = Vulkan::SmallDrawPolicy;
    CHECK(Policy::MustShow(1.0f, true));
    CHECK_FALSE(Policy::MustShow(0.99f, true));
    CHECK_FALSE(Policy::MustShow(0.25f, true));
    CHECK(Policy::MustShow(0.25f, false));
    CHECK_FALSE(Policy::MustShow(0.24f, false));
    CHECK_FALSE(Policy::MustShow(0.0f, false));
}

TEST_CASE("Only recent compatible color targets request input usage", "[video_core][vulkan]") {
    using Policy = Vulkan::InputAttachmentPolicy;
    Policy history;
    const Policy::Key a{1, 256, 512, 256, 0, true};
    const Policy::Key b{2, 512, 1024, 512, 0, true};
    const Policy::Key c{3, 256, 512, 256, 0, true};
    CHECK_FALSE(history.Wants(a, true));
    history.Note(a);
    CHECK(history.Wants(a, true));
    CHECK_FALSE(history.Wants(a, false));
    CHECK_FALSE(history.Wants({1, 256, 512, 256, 1, true}, true));
    CHECK_FALSE(history.Wants({1, 256, 512, 256, 0, false}, true));
    CHECK_FALSE(history.Wants({1, 256, 512, 512, 0, true}, true));
    CHECK_FALSE(history.Wants({1, 256, 256, 256, 0, true}, true));
    history.Note(b);
    history.Note(a);
    history.Note(a);
    CHECK(history.Wants(b, true));
    history.Note(c);
    CHECK_FALSE(history.Wants(b, true));
    CHECK(history.Wants(a, true));
    for (unsigned i = 1; i < Policy::Thresholds::LIFETIME; ++i) {
        history.TickFrame();
    }
    CHECK(history.Wants(a, true));
    history.Note(c);
    history.TickFrame();
    CHECK_FALSE(history.Wants(a, true));
    CHECK(history.Wants(c, true));
    history.Reset();
    CHECK_FALSE(history.Wants(c, true));
}

TEST_CASE("Presentation checks stale GPU progress before backing off", "[video_core][vulkan]") {
    struct Progress {
        std::uint64_t known = 4;
        std::uint64_t completed = 5;
        unsigned refreshes = 0;
        bool IsFree(std::uint64_t tick) const { return known >= tick; }
        void Refresh() {
            ++refreshes;
            known = completed;
        }
    } gpu;
    using Vulkan::AcquireSlotPolicy;
    CHECK(AcquireSlotPolicy::Poll(gpu, 0));
    CHECK(AcquireSlotPolicy::Poll(gpu, 4));
    CHECK(gpu.refreshes == 0);
    CHECK(AcquireSlotPolicy::Poll(gpu, 5));
    CHECK(gpu.refreshes == 1);
    CHECK_FALSE(AcquireSlotPolicy::Poll(gpu, 6));
    CHECK(gpu.refreshes == 2);
    gpu.completed = 6;
    CHECK(AcquireSlotPolicy::Poll(gpu, 6));
}
