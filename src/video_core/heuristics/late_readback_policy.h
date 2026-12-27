// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include "common/common_types.h"

namespace VideoCore {

/**
 * Isolated zero-cost recurring small-readback promotion policy for RasterizerCache.
 *
 * Identifies small single-level colour or depth/stencil targets (`<= LATE_PIXELS`) that the guest
 * reads back on at least `LATE_STREAK` recurring frames (within `LATE_FRAME_GAP` frames of the
 * previous read), promoting them to asynchronous one-frame-late readbacks so the CPU avoids
 * stalling on the GPU.
 *
 * Pure C++ with no Vulkan or RasterizerCache dependencies for headless unit testing.
 */
class LateReadbackPolicy {
public:
    // One instance per permit and source. Dirty ownership survives a late delivery,
    // so it cannot distinguish a fresh draw from the image already in flight.
    class Download {
    public:
        [[nodiscard]] bool Begin(u64 modification_tick) {
            if (submitted == modification_tick)
                return false;
            submitted = modification_tick;
            return true;
        }

        void Reset() {
            submitted.reset();
        }

    private:
        std::optional<u64> submitted;
    };

    struct Thresholds {
        /// Max pixel count of a small colour or depth/stencil target eligible for async
        /// one-frame-late readback.
        static constexpr u32 LATE_PIXELS = 256;
        /// Consecutive recurring readback frames required before promoting to late readback.
        static constexpr u32 LATE_STREAK = 8;
        /// Max frame gap between two reads to continue the recurring-readback streak.
        static constexpr u64 LATE_FRAME_GAP = 4;
        /// Max tracked recurring small readback surfaces.
        static constexpr std::size_t MAX_ENTRIES = 16;
    };

    struct Entry {
        PAddr addr{};
        u32 size{};
        u64 last_read_frame{};
        u32 streak{};
        bool late{};
        bool reported{};
    };

    struct Decision {
        bool promoted{};
        bool newly_promoted{};
        std::size_t slot{};
    };

    [[nodiscard]] static constexpr bool IsEligible(u32 width, u32 height, u32 levels) noexcept {
        return levels == 1 && static_cast<u64>(width) * height <= Thresholds::LATE_PIXELS;
    }

    // A DMA spanning several targets cannot use a single target's exemption.
    static constexpr bool CoversRead(PAddr base, u32 bytes, PAddr addr, u32 size) noexcept {
        return size && addr >= base && u64{addr} + size <= u64{base} + bytes;
    }

    // Only the first row ending beyond the beginning of the target can be
    // the first overlap. Avoid scanning hundreds of rows for each active slot.
    static constexpr bool TouchesRows(PAddr base, u32 bytes, PAddr addr, u32 width,
                                      u32 stride, u32 rows) noexcept {
        if (!bytes || !width || !rows || u64{base} + bytes <= addr)
            return false;
        if (base < u64{addr} + width)
            return true;
        if (!stride)
            return false;
        const u64 first = (u64{base} - addr - width) / stride + 1;
        return first < rows && u64{addr} + first * stride < u64{base} + bytes;
    }

    /// Records a guest CPU readback of `(addr, size)` on `frame`.
    [[nodiscard]] Decision NoteRead(PAddr addr, u32 size, u64 frame) noexcept {
        std::size_t slot = count;
        for (std::size_t i = 0; i < count; i++) {
            if (entries[i].addr == addr && entries[i].size == size) {
                slot = i;
                break;
            }
        }
        if (slot == count) {
            if (count < Thresholds::MAX_ENTRIES) {
                ++count;
            } else {
                // Only promoted entries can own a pending download or exempt
                // guest memory. Keep those and any streak that can still grow.
                for (std::size_t i = 0; i < count; ++i) {
                    const auto& e = entries[i];
                    if (!e.late && frame > e.last_read_frame &&
                        frame - e.last_read_frame > Thresholds::LATE_FRAME_GAP &&
                        (slot == count || e.last_read_frame < entries[slot].last_read_frame))
                        slot = i;
                }
                if (slot == count)
                    return {};
            }
            entries[slot] = Entry{.addr = addr, .size = size};
        }
        Entry& entry = entries[slot];
        if (frame != entry.last_read_frame) {
            entry.streak = (entry.last_read_frame != 0 &&
                            frame - entry.last_read_frame <= Thresholds::LATE_FRAME_GAP)
                               ? entry.streak + 1
                               : 1;
            entry.last_read_frame = frame;
        }
        if (entry.streak < Thresholds::LATE_STREAK) {
            return Decision{.promoted = false, .newly_promoted = false, .slot = slot};
        }
        const bool newly = !entry.reported;
        entry.reported = true;
        entry.late = true;
        return Decision{.promoted = true, .newly_promoted = newly, .slot = slot};
    }

    [[nodiscard]] std::size_t Count() const noexcept {
        return count;
    }

    [[nodiscard]] const Entry& EntryAt(std::size_t index) const noexcept {
        return entries[index];
    }

    // The cache has dropped both the ticket and its staging reservation.
    // A live streak can still be renewed. A stale one may now be evicted.
    void Retire(std::size_t slot) noexcept {
        entries[slot].late = false;
    }

    void Reset() noexcept {
        entries = {};
        count = 0;
    }

private:
    std::array<Entry, Thresholds::MAX_ENTRIES> entries{};
    std::size_t count{};
};

} // namespace VideoCore
