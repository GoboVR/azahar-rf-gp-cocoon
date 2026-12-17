// Licensed under GPLv2 or any later version
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <mutex>

namespace Frontend::Bezel {
#ifdef ANDROID
// Source extent followed by top, bottom and optional hybrid rectangles.
using Windows = std::array<std::int32_t, 14>;
void Publish(bool secondary, const Windows& windows);
#endif
// Image size followed by two rectangles (x,y,w,h). No settings are mutated.
using Geometry = std::array<std::int32_t, 10>;
inline std::mutex mutex;
inline Geometry active{};
inline bool portrait{};

inline bool Valid(const Geometry& g) {
    if (g[0] <= 0 || g[1] <= 0 || g[0] > 16384 || g[1] > 16384)
        return false;
    for (int i : {2, 6}) {
        if (g[i] < 0 || g[i + 1] < 0 || g[i + 2] <= 0 || g[i + 3] <= 0 ||
            g[i] > g[0] - g[i + 2] || g[i + 1] > g[1] - g[i + 3])
            return false;
    }
    return true;
}

inline void Set(bool vertical, const Geometry& g) {
    std::scoped_lock lock{mutex};
    portrait = vertical;
    active = Valid(g) ? g : Geometry{};
}

inline void Apply(auto& layout, bool vertical, bool swapped) {
    std::scoped_lock lock{mutex};
    if (!active[0] || portrait != vertical || !layout.width || !layout.height)
        return;
    const auto scale = [](std::int32_t pos, std::int32_t from, std::uint32_t to) {
        return static_cast<std::uint32_t>((std::uint64_t(pos) * to + from / 2) / from);
    };
    auto place = [&](auto& rect, int i) {
        const auto x = std::min(layout.width - 1, scale(active[i], active[0], layout.width));
        const auto y = std::min(layout.height - 1, scale(active[i + 1], active[1], layout.height));
        rect = {x, y, std::max(x + 1, scale(active[i] + active[i + 2], active[0], layout.width)),
                std::max(y + 1, scale(active[i + 1] + active[i + 3], active[1], layout.height))};
    };
    place(layout.top_screen, swapped ? 6 : 2);
    place(layout.bottom_screen, swapped ? 2 : 6);
}
} // namespace Frontend::Bezel
