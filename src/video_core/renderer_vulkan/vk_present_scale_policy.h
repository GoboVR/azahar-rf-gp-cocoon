// Licensed under GPLv3 or any later version
#pragma once

#include <cstdint>

namespace Vulkan {

/// One decision per drawn rectangle, including both views of a duplicated screen.
class PresentScalePolicy {
public:
    struct Thresholds {
        /// The existing 2% tolerance keeps layout rounding from switching filters at 1:1.
        static constexpr float SCALE_RATIO = 1.02f;
    };

    /// Published as one byte per screen for the Android graphics dialog.
    enum class Filter : std::uint8_t {
        Hidden = 0, Nearest = 1, Linear = 2, SGSR = 3, Edge = 4, Light = 5, Cubic = 6,
        Area = 7, Post = 8, Stereo = 9, Mixed = 10, Smooth = 11,
    };

    struct Decision {
        Filter filter;
        bool linear;
    };

    /// Source and output must be in the same orientation. Hidden means no available upscaler.
    static constexpr Decision Choose(float src_x, float src_y, float dst_x, float dst_y,
                                     Filter upscaler, bool area, bool linear) {
        const Decision plain{linear ? Filter::Linear : Filter::Nearest, linear};
        if (src_x <= 1 || src_y <= 1 || dst_x <= 0 || dst_y <= 0) {
            return plain;
        }
        constexpr float ratio = Thresholds::SCALE_RATIO;
        // Area combines adjacent texels through linear filtering. Its footprint is one
        // texel on an unshrunk axis, also handling half-width stereo and mixed scaling.
        if (area && (src_x > dst_x * ratio || src_y > dst_y * ratio)) {
            return {Filter::Area, true};
        }
        if (upscaler != Filter::Hidden && dst_x > src_x * ratio && dst_y > src_y * ratio) {
            return {upscaler, true};
        }
        return plain;
    }

    constexpr void Include(bool bottom, Filter filter) {
        auto& previous = screens[bottom];
        previous = previous == Filter::Hidden || previous == filter ? filter : Filter::Mixed;
    }

    constexpr std::uint32_t Packed() const {
        return std::uint32_t(screens[0]) | (std::uint32_t(screens[1]) << 8);
    }

    void Reset() {
        *this = {};
    }

private:
    Filter screens[2]{};
};

} // namespace Vulkan
