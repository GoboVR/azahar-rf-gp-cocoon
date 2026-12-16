// Licensed under GPLv2 or any later version
#pragma once

namespace VideoCore {

/// Android can scale a filtered image in the compositor. During dynamic resolution
/// changes the lower screen may briefly come from a 1x cache refill. Keep its
/// dedicated swapchain at the configured output size throughout those changes.
struct SecondaryOutputPolicy {
    static constexpr bool UseStableOutput(bool secondary, bool top, bool bottom, bool dynamic) {
        return secondary && !top && bottom && dynamic;
    }
};

} // namespace VideoCore
