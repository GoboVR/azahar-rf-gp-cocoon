// Licensed under GPLv3 or any later version
#ifdef __ANDROID__

#include <chrono>
#include <new>
#include <stdexcept>
#include <string>
#include "common/cityhash.h"
#include "common/logging/log.h"
#include "core/memory.h"
#include "video_core/renderer_vulkan/ui_hd.h"
#include "video_core/renderer_vulkan/vk_font_atlas.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/utils.h"

namespace Vulkan {
namespace {
using Policy = VideoCore::FontAtlasPolicy;
using T = Policy::Thresholds;
using Bytes = std::span<const u8>;

u64 Hash(Bytes bytes) {
    return Common::CityHash64(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

std::vector<u8> Decode(Bytes raw, u32 width, u32 height, u32 bits) {
    std::vector<u8> mask(width * height);
    for (u32 y = 0; y < height; ++y) {
        for (u32 x = 0; x < width; ++x) {
            const u32 p = (y & ~7u) * width + (x & ~7u) * 8 + VideoCore::MortonInterleave(x, y);
            mask[y * width + x] = bits == 8 ? raw[p] : ((raw[p / 2] >> (4 * (p & 1))) & 15) * 17;
        }
    }
    return mask;
}

constexpr u32 Columns = T::COLUMNS; // HdGlyphs.render output layout.
u32 TileOffset(u32 i, u32 w, u32 h) {
    return i / Columns * Columns * w * h + i % Columns * w;
}

// JNI returns no buffer if the rasterizer is unavailable. Propagate that through the
// worker future so Poll defers the entire job, even when another candidate matched.
// Missing individual glyphs have zero-filled tiles in a valid buffer.
std::vector<u8> DrawTiles(const std::u16string& text, u32 width, u32 height) {
    auto tiles = UiHd::DrawGlyphs(text, width, height);
    if (tiles.empty())
        throw std::runtime_error("HD glyph rasterizer unavailable");
    return tiles;
}

// Compare the expected codepoints against unrelated cells on the very same sheet.
// Never pick a codepoint by nearest visual match.
bool Verify(const Policy::Page& page, Bytes mask, u32 width) {
    const auto& cells = page.cells;
    const auto cell = [&](u32 i) -> const auto& {
        return cells[i * (cells.size() - 1) / (T::SAMPLES - 1)];
    };
    std::u16string text;
    text.reserve(T::SAMPLES);
    for (u32 i = 0; i < T::SAMPLES; ++i)
        text.push_back(static_cast<char16_t>(cell(i).code));
    const u32 w = cell(0).w, h = cell(0).h;
    const auto preview = DrawTiles(text, w * T::SCALE, h * T::SCALE);
    std::vector<u8> tile(w * h);
    double correct{}, other{};
    u32 wins{};
    for (u32 i = 0; i < T::SAMPLES; ++i) {
        const u32 start = TileOffset(i, w * T::SCALE, h * T::SCALE);
        for (u32 y = 0; y < h; ++y) {
            for (u32 x = 0; x < w; ++x) {
                u32 sum{};
                for (u32 dy = 0; dy < T::SCALE; ++dy)
                    for (u32 dx = 0; dx < T::SCALE; ++dx)
                        sum += preview[start + (y * T::SCALE + dy) * Columns * w * T::SCALE +
                                       x * T::SCALE + dx];
                tile[y * w + x] = sum / (T::SCALE * T::SCALE);
            }
        }
        const double a = Policy::Similarity(mask, width, cell(i), tile);
        const double b = Policy::Similarity(mask, width, cell((i + 1) % T::SAMPLES), tile);
        correct += a;
        other += b;
        wins += a > b;
    }
    LOG_DEBUG(Render_Vulkan, "[UIHD] table U+{:04X} wins={} similarity={:.3f} control={:.3f}",
              cell(0).code, wins, correct / T::SAMPLES, other / T::SAMPLES);
    return Policy::Matches(wins, correct, other);
}

// Android centres each reference glyph. Fit just its ink back into the game's
// original ink rectangle, so a low period and a high quote stay on their baselines.
struct Ink {
    u32 x{}, y{}, w{}, h{};
};

Ink Measure(const u8* src, u32 pitch, u32 width, u32 height, u8 threshold) {
    u32 left = width, top = height, right{}, bottom{};
    for (u32 y = 0; y < height; ++y) {
        for (u32 x = 0; x < width; ++x) {
            if (src[y * pitch + x] < threshold)
                continue;
            left = std::min(left, x);
            top = std::min(top, y);
            right = std::max(right, x + 1);
            bottom = y + 1;
        }
    }
    if (!right)
        return {};
    return {left, top, right - left, bottom - top};
}

// The source can be a narrow ASCII mark or a full CJK cell. Rasterize them in
// one square-tile batch, then area-sample to avoid dropping fine dots and lines.
constexpr u32 MarkSide = 24 * T::SCALE;

bool StampMark(const Policy::Cell& c, Bytes mask, u32 width, u32 height, const u8* tile,
               std::span<u8> result) {
    if (c.x + c.w > width || c.y + c.h > height)
        return false;
    const auto original = Measure(mask.data() + c.y * width + c.x, width, c.w, c.h, 48);
    if (!original.w)
        return false;
    const u32 stride = MarkSide * Columns;
    const auto ink = Measure(tile, stride, MarkSide, MarkSide, 8);
    if (!ink.w)
        return false;
    // Don't stretch a horizontal ellipsis into a vertical one (or vice versa).
    const auto a = original.w * ink.h, b = original.h * ink.w;
    if (std::max(a, b) > 3 * std::min(a, b))
        return false;

    const u32 pitch = width * T::SCALE;
    // All three passes write the final Vulkan row order directly.
    const auto row = [&](u32 y) {
        return result.data() + ((height - c.y) * T::SCALE - 1 - y) * pitch + c.x * T::SCALE;
    };
    for (u32 y = 0; y < c.h * T::SCALE; ++y)
        std::fill_n(row(y), c.w * T::SCALE, 0);
    tile += ink.y * stride + ink.x;
    const u32 w = original.w * T::SCALE, h = original.h * T::SCALE;
    const u32 area = ink.w * ink.h;
    for (u32 y = 0; y < h; ++y) {
        auto* dest = row(original.y * T::SCALE + y) + original.x * T::SCALE;
        const u32 y0 = y * ink.h, y1 = y0 + ink.h;
        for (u32 x = 0; x < w; ++x) {
            const u32 x0 = x * ink.w, x1 = x0 + ink.w;
            u32 sum{};
            for (u32 sy = y0 / h; sy * h < y1; ++sy) {
                const u32 dy = std::min(y1, (sy + 1) * h) - std::max(y0, sy * h);
                for (u32 sx = x0 / w; sx * w < x1; ++sx) {
                    const u32 dx = std::min(x1, (sx + 1) * w) - std::max(x0, sx * w);
                    sum += tile[sy * stride + sx] * dx * dy;
                }
            }
            dest[x] = static_cast<u8>((sum + area / 2) / area);
        }
    }
    return true;
}

std::vector<u8> DrawCells(std::span<const Policy::Cell> cells, u32 width, u32 height) {
    std::u16string text;
    text.reserve(cells.size());
    for (const auto& c : cells)
        text.push_back(static_cast<char16_t>(c.code));
    return DrawTiles(text, width, height);
}

bool HasInk(const u8* src, u32 pitch, u32 width, u32 height) {
    for (u32 y = 0; y < height; ++y) {
        const auto* row = src + y * pitch;
        if (std::any_of(row, row + width, [](u8 a) { return a != 0; }))
            return true;
    }
    return false;
}

u32 RedrawMarks(const Policy::Page& page, Bytes mask, u32 width, u32 height,
                std::span<u8> result) {
    constexpr auto batch = T::BATCH_BYTES / (MarkSide * MarkSide * Columns) * Columns;
    u32 drawn{};
    for (std::size_t start = 0; start < page.marks.size(); start += batch) {
        const auto part = std::span{page.marks}.subspan(
            start, std::min<std::size_t>(batch, page.marks.size() - start));
        const auto tiles = DrawCells(part, MarkSide, MarkSide);
        for (u32 i = 0; i < part.size(); ++i) {
            const u8* tile = tiles.data() + TileOffset(i, MarkSide, MarkSide);
            drawn += StampMark(part[i], mask, width, height, tile, result);
        }
    }
    return drawn;
}

std::vector<u8> Redraw(const Policy::Page& page, Bytes mask, u32 width, u32 height) {
    const auto& cells = page.cells;
    // A hash-verified standard sheet can contain punctuation alone.
    if (cells.empty() && page.marks.empty())
        return {};
    // Start with the game mask so missing and ambiguous glyphs are untouched.
    const u32 pitch = width * T::SCALE;
    std::vector<u8> result(pitch * height * T::SCALE);
    // Keep the vertical pass rounded to eight bits before filtering horizontally.
    // Only the current scanline is needed, even on a full 1024x1024 page.
    const auto sample = [](const u8* src, u32 count, u32 step, u32 i, u32 k) -> u8 {
        const bool left = k < T::SCALE / 2;
        const u32 j = left ? (i == 0 ? 0 : i - 1) : std::min(i + 1, count - 1);
        const u32 part = left ? T::SCALE - 1 - 2 * k : 2 * k + 1 - T::SCALE;
        return (src[step * i] * (2 * T::SCALE - part) + src[step * j] * part + T::SCALE) /
               (2 * T::SCALE);
    };
    std::vector<u8> row(width);
    for (u32 y = 0; y < height * T::SCALE; ++y) {
        for (u32 x = 0; x < width; ++x)
            row[x] = sample(mask.data() + x, height, width, y / T::SCALE, y % T::SCALE);
        auto* dst = result.data() + (height * T::SCALE - 1 - y) * pitch;
        for (u32 x = 0; x < width; ++x)
            for (u32 k = 0; k < T::SCALE; ++k)
                dst[x * T::SCALE + k] = sample(row.data(), width, 1, x, k);
    }
    u32 drawn{};
    for (std::size_t start = 0; start < cells.size();) {
        const u32 w = cells.front().w * T::SCALE, h = cells.front().h * T::SCALE;
        const u32 batch = Policy::BatchSize(cells.front().w, cells.front().h);
        if (!batch)
            return {};
        const auto part =
            std::span{cells}.subspan(start, std::min<std::size_t>(batch, cells.size() - start));
        const auto tiles = DrawCells(part, w, h);
        for (u32 i = 0; i < part.size(); ++i) {
            const auto& c = part[i];
            const u8* src = tiles.data() + TileOffset(i, w, h);
            if (!HasInk(src, w * Columns, w, h) ||
                !HasInk(mask.data() + c.y * width + c.x, width, c.w, c.h))
                continue;
            for (u32 y = 0; y < h; ++y)
                std::copy_n(src + y * w * Columns, w,
                            result.data() + ((height - c.y) * T::SCALE - 1 - y) * pitch +
                                c.x * T::SCALE);
            ++drawn;
        }
        start += part.size();
    }
    const u32 marks = RedrawMarks(page, mask, width, height, result);
    if (!drawn && !marks)
        return {};
    LOG_INFO(Render_Vulkan,
             "[UIHD] Redrew {} of {} Han glyphs, {} of {} marks, {}x{} {}x {}", drawn,
             cells.size(), marks, page.marks.size(), width, height, T::SCALE,
             page.hash ? "BCFNT" : "packed");
    return result;
}
} // namespace

void Surface::NoteFontUpload(Bytes data, bool complete) {
    using Format = VideoCore::PixelFormat;
    font_source_hash = 0;
    if (complete && (pixel_format == Format::A4 || pixel_format == Format::A8) &&
        UiHd::mode.load(std::memory_order_relaxed) == 7 && is_tiled && levels == 1 &&
        width == stride && Policy::Eligible(width, height) && !IsScaled() && !IsCustom() &&
        data.size() == width * height * GetFormatBpp() / 8) {
        font_source_hash = Hash(data);
        // ValidateSurface follows this upload with one MarkValid. Any later
        // GPU write, partial update or invalidation must disqualify this hash.
        font_source_tick = ModificationTick() + 1;
    }
}

void FontAtlasCache::Inspect(Memory::MemorySystem& memory) {
    if (!NeedsInspection())
        return;
    const auto before = policy.Pages().size();
    policy.Inspect({memory.GetFCRAMPointer(0), Memory::FCRAM_N3DS_SIZE}, Hash, &cache);
    // A busy decoder can stretch a scan beyond the retry delay. Start backoff
    // at the last request during discovery rather than immediately rescanning.
    if (policy.Finished())
        policy.Started(last_request);
    if (before != policy.Pages().size() || policy.Finished())
        LOG_INFO(Render_Vulkan, "[UIHD] Font discovery pages={} finished={}", policy.Pages().size(),
                 policy.Finished());
}

Surface* FontAtlasCache::Lookup(Surface& source, Memory::MemorySystem& memory, u64 frame) {
    if (!requested) {
        requested = true;
        policy.Started(frame);
    }
    last_request = frame;
    // A full upload already hashed the bytes. Recreated surfaces and identical
    // uploads can reuse the same mask, but never reinterpret its size or format.
    const Key key{source.font_source_hash, source.width, source.height, source.GetFormatBpp()};
    const auto revision = policy.Revision();
    const auto slot = cache.Find(key, revision, frame);
    if (slot && *slot < images.size()) {
        policy.Ready(frame, true);
        return images[*slot].get();
    }
    // A fifth page in a busy working set can request a slow refresh. Recheck
    // admission on the next draw without caching a temporary lack of space.
    const bool can_start = !slot && !pending.valid() && policy.CanAttempt(frame) && cache.CanAdmit();
    if (!policy.Ready(frame, false, !can_start)) {
        // An empty completed scan is a negative match for this revision too.
        if (!slot && policy.Finished())
            cache.Reject(key, revision);
        return nullptr;
    }
    if (!can_start)
        return nullptr;
    const u32 size = key.width * key.height * key.bits / 8;
    if (memory.PhysicalBytesFrom(source.addr) < size)
        return nullptr;
    std::vector<Policy::Page> candidates;
    try {
        for (const auto& page : policy.Pages()) {
            if (key.Matches(page))
                candidates.push_back(page);
        }
    } catch (const std::bad_alloc&) {
        policy.Defer(frame);
        return nullptr;
    }
    if (candidates.empty()) {
        cache.Reject(key, revision);
        return nullptr;
    }
    // The worker owns only a copy, never a guest memory pointer or a Vulkan resource.
    const u8* src = memory.GpuRead(source.addr, size);
    if (!src)
        return nullptr;
    try {
        pending =
            std::async(std::launch::async,
                       [key, revision, raw = std::vector<u8>(src, src + size),
                        pages = std::move(candidates)]() -> Result {
                           Result result{key, revision, {}};
                           if (Hash(raw) != key.hash)
                               return result;
                           const auto mask = Decode(raw, key.width, key.height, key.bits);
                           const Policy::Page* selected{};
                           for (const auto& page : pages) {
                               if (!page.hash && !Verify(page, mask, key.width))
                                   continue;
                               if (selected)
                                   return result;
                               selected = &page;
                           }
                           if (selected) {
                               result.alpha = Redraw(*selected, mask, key.width, key.height);
                           }
                           return result;
                       });
    } catch (const std::exception&) {
        policy.Defer(frame);
        LOG_WARNING(Render_Vulkan, "[UIHD] Cannot start font worker");
    }
    return nullptr;
}

void FontAtlasCache::Poll(TextureRuntime& runtime, u64 frame) {
    for (std::size_t i = 0; i < images.size(); ++i) {
        if (images[i] && !cache.Resident(i)) {
            Retire(images[i]);
        }
    }
    if (!pending.valid() || pending.wait_for(std::chrono::seconds{0}) != std::future_status::ready)
        return;
    Result result{};
    try {
        result = pending.get();
    } catch (const std::exception&) {
        policy.Defer(frame);
        LOG_WARNING(Render_Vulkan, "[UIHD] Font generation failed");
        return;
    }
    // A streaming game may upload A and B at the same address every frame.
    // The worker verified a private copy. Admit by content, never by address.
    // A changed mapping still invalidates all outstanding work.
    if (result.revision != policy.Revision())
        return;
    if (result.alpha.empty()) {
        policy.Failed(frame);
        cache.Reject(result.key, result.revision);
        return;
    }
    if (!cache.CanAdmit())
        return;
    const auto device = runtime.GetInstance().GetPhysicalDevice();
    const auto features = device.getFormatProperties(vk::Format::eR8Unorm).optimalTilingFeatures;
    constexpr auto required = vk::FormatFeatureFlagBits::eSampledImage |
                              vk::FormatFeatureFlagBits::eSampledImageFilterLinear |
                              vk::FormatFeatureFlagBits::eTransferDst;
    const u32 width = result.key.width * T::SCALE;
    const u32 height = result.key.height * T::SCALE;
    if ((features & required) != required ||
        std::max(width, height) > device.getProperties().limits.maxImageDimension2D) {
        cache.Reject(result.key, result.revision);
        return;
    }
    VideoCore::SurfaceParams params{};
    params.width = width;
    params.height = height;
    params.pixel_format = VideoCore::PixelFormat::A8;
    params.UpdateParams();
    try {
        // Include both the new mask and any slot it might displace.
        runtime.ReserveFontRetirement(images.size() + 1);
    } catch (const std::bad_alloc&) {
        policy.Defer(frame);
        return;
    }
    auto image = Surface::TryCreateFontMask(runtime, params);
    if (!image) {
        policy.Defer(frame);
        LOG_WARNING(Render_Vulkan, "[UIHD] Insufficient memory for font mask, keeping game texture");
        return;
    }
    const auto staging = runtime.FindStaging(params.size, true);
    std::copy_n(result.alpha.data(), params.size, staging.mapped.data());
    image->Upload({staging.offset, staging.size, params.GetRect(), 0}, staging);
    LOG_INFO(Render_Vulkan, "[UIHD] Ready {}x{} R8 atlas, {} bytes", params.width, params.height,
             params.size);
    // Only evict a working page after the replacement has been uploaded.
    auto& slot = images[cache.Save(result.key)];
    Retire(slot);
    slot = std::move(image);
    policy.Succeeded();
}

// A descriptor may still refer to the image in a submitted frame. These sample-only
// surfaces have just the base handle and use the same deferred release as other images.
void FontAtlasCache::Retire(std::unique_ptr<Surface>& image) {
    if (image) {
        image->runtime.RetireFont(std::move(image->handles[Type::Base]));
        image.reset();
    }
}

bool FontAtlasCache::DrainDisabled() {
    // Retire on the GPU thread even if a CPU job is still rendering. It owns
    // copies, so we can release the tables without waiting for JNI.
    for (auto& image : images)
        Retire(image);
    policy.Reset();
    cache.Reset();
    return !pending.valid() ||
           pending.wait_for(std::chrono::seconds{0}) == std::future_status::ready;
}

FontAtlasCache::~FontAtlasCache() {
    pending = {};
    for (auto& image : images)
        Retire(image);
}

} // namespace Vulkan
#endif
