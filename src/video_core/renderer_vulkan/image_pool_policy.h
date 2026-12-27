// Licensed under GPLv2 or any later version
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace Vulkan::ImagePoolPolicy {
using Size = std::uint64_t;
using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;
constexpr Size MiB = 1ULL << 20;
constexpr Size BlockBytes = 64 * MiB;

struct Thresholds {
    /// Keep room for a pair of large color/depth targets before the pool stabilizes.
    static constexpr Size HEADROOM = 32 * MiB;
    /// After trimming a sustained surplus, prefetch for one large target at a time.
    static constexpr Size COMPACT_HEADROOM = 16 * MiB;
    /// Leave a contiguous allocation for a large target even in a fragmented pool.
    static constexpr Size MIN_FREE_RANGE = 16 * MiB;
    /// Avoid releasing a block if doing so leaves less than this much total slack.
    static constexpr Size TRIM_RESERVE = 24 * MiB;
    /// Ignore short pauses in rendering before retiring an empty block.
    static constexpr auto IDLE = std::chrono::seconds{12};
    /// Space out releases to avoid repeated growth and trimming across scenes.
    static constexpr auto COOLDOWN = std::chrono::seconds{90};
};

// Keep the normal prefetch threshold until we have observed a spare block
// staying empty. A new burst still gets space for the next colour/depth pair.
constexpr Size Reserve(Size request, bool compact, Size capacity = BlockBytes) {
    const Size minimum = compact ? Thresholds::COMPACT_HEADROOM : Thresholds::HEADROOM;
    return std::min(capacity, std::max(minimum * capacity / BlockBytes, 2 * request));
}

constexpr bool CanTrim(std::size_t blocks, Size available, Time now, Time last_growth,
                       Time next_trim, bool busy, Size capacity = BlockBytes) {
    return !busy && blocks > 1 &&
           available >= capacity + Thresholds::TRIM_RESERVE * capacity / BlockBytes &&
           now >= next_trim && now - last_growth >= Thresholds::IDLE;
}

constexpr Size MinFreeRange(Size capacity) {
    return Thresholds::MIN_FREE_RANGE * capacity / BlockBytes;
}
} // namespace Vulkan::ImagePoolPolicy
