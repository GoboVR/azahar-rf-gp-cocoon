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
constexpr Size Headroom = 32 * MiB;
constexpr auto Idle = std::chrono::seconds{12};
constexpr auto Cooldown = std::chrono::seconds{90};

constexpr bool LowRam(Size pages, Size page_bytes) {
    return pages && page_bytes && pages <= (4096 * MiB) / page_bytes;
}

// Keep the normal prefetch threshold until we have observed a spare block
// staying empty. A new burst still gets space for the next colour/depth pair.
constexpr Size Reserve(Size request, bool compact) {
    return std::min(BlockBytes, std::max(compact ? 16 * MiB : Headroom, 2 * request));
}

constexpr bool CanTrim(std::size_t blocks, Size available, Time now, Time last_growth,
                       Time next_trim, bool busy) {
    return !busy && blocks > 1 && available >= BlockBytes + 24 * MiB &&
           now >= next_trim && now - last_growth >= Idle;
}

constexpr bool IdleBlock(Size used, Time since, Time now, Size largest_remaining_range) {
    return used == 0 && now - since >= Idle && largest_remaining_range >= 16 * MiB;
}
} // namespace Vulkan::ImagePoolPolicy
