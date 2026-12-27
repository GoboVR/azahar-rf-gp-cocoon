// Licensed under GPLv3 or any later version
#pragma once

namespace Vulkan {

// Stateless. The caller has already handled one-shot targets and ready pipelines.
struct SmallDrawPolicy {
    struct Thresholds {
        /// Preserve the existing quarter-viewport cutoff for replacement and depth passes.
        static constexpr float PASS_SHARE = 0.25f;
        /// A clipped box spanning both axes can hide the entire previous scene during a fade.
        static constexpr float FULL_VIEWPORT = 1.0f;
    };

    static constexpr bool MustShow(float share, bool overlay) {
        return share >= (overlay ? Thresholds::FULL_VIEWPORT : Thresholds::PASS_SHARE);
    }
};

} // namespace Vulkan
