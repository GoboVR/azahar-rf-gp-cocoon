// Licensed under GPLv2 or any later version
#pragma once

namespace Vulkan {

/// Per swapchain, owned by the presentation thread. No GPU resources are retained.
class OutputPolicy {
public:
    enum class Mode { Fifo, Immediate, Mailbox };

    struct Thresholds {
        /// Preserve the existing relative tolerance (51/50) for layout rounding.
        static constexpr unsigned SCALE_BASE = 50;
        /// A lower-resolution refill can last two refreshes (~30 ms at 60 Hz).
        static constexpr unsigned SHRINK_FRAMES = 3;
        /// Ignore a tapped turbo shortcut for about a tenth of a second at 60 Hz.
        static constexpr unsigned MODE_FRAMES = 6;
    };

    static constexpr Mode Preferred(bool vsync, double speed, bool low_refresh, bool immediate,
                                    bool mailbox) {
        if (!immediate && !mailbox) {
            return Mode::Fifo;
        }
        if (!vsync) {
            return immediate ? Mode::Immediate : Mode::Mailbox;
        }
        if (speed == 0 || speed > 100 || low_refresh) {
            return mailbox ? Mode::Mailbox : Mode::Immediate;
        }
        return Mode::Fifo;
    }

    // A zero native scale denotes the configured output size, larger than any
    // active native reduction. Never delay an increase or an explicit resize.
    bool Recreate(unsigned applied, unsigned wanted, bool percent_changed, Mode current, Mode next) {
        constexpr auto base = Thresholds::SCALE_BASE;
        // The native cap may already be below both slider settings.
        if ((percent_changed && (!wanted || !applied || wanted != applied)) ||
            (applied && (!wanted || wanted * base > applied * (base + 1)))) {
            return true;
        }
        if (!wanted || (applied && wanted * (base + 1) >= applied * base)) {
            smaller = 0;
        } else if (++smaller >= Thresholds::SHRINK_FRAMES) {
            return true;
        }
        if (next == current || next != pending) {
            pending = next;
            changes = 0;
        }
        return next != current && ++changes >= Thresholds::MODE_FRAMES;
    }

    void Reset() {
        *this = {};
    }

private:
    unsigned smaller{};
    unsigned changes{};
    Mode pending{};
};

} // namespace Vulkan
