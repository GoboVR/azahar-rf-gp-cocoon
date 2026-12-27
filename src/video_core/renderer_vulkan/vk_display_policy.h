// Licensed under GPLv3 or any later version
#pragma once

#include <cstdint>

namespace Vulkan {

class DisplayPolicy {
public:
    struct Thresholds {
        /// The linear display path requires a pitch aligned to four pixels.
        static constexpr unsigned PITCH_ALIGNMENT = 4;
    };
    struct Input {
        std::uint32_t width, height, stride, bpp, available, limit;
    };
    enum class Error { None, Address, Format, Stride, Extent, Surface };
    struct Decision {
        Error error;
        bool retry;
        bool report;
    };

    template <typename Lookup>
    Decision Resolve(const Input& in, Lookup lookup) {
        if (!in.bpp)
            return Reject(Error::Format);
        if (!in.stride || in.stride % in.bpp)
            return Reject(Error::Stride);
        const auto pitch = in.stride / in.bpp;
        if (pitch % Thresholds::PITCH_ALIGNMENT)
            return Reject(Error::Stride);
        // The rasterizer crops width to pitch, but may allocate a full pitch per row.
        if (!in.width || !in.height || pitch > in.limit || in.height > in.limit)
            return Reject(Error::Extent);
        if (std::uint64_t{in.stride} * in.height > in.available)
            return Reject(Error::Address);
        if (!lookup(pitch))
            return Reject(Error::Surface);
        failed = false;
        return {Error::None, false, false};
    }

    void Filled() {
        failed = false;
    }

    void Reset() {
        Filled();
        reported = 0;
    }

private:
    Decision Reject(Error error) {
        // Retry even with duplicate skipping. A persistently disabled LCD must not
        // force continuous redraws. Subsequent swaps already notify the compositor.
        const auto bit = 1u << static_cast<unsigned>(error);
        const Decision result{error, !failed, !(reported & bit)};
        failed = true;
        reported |= bit;
        return result;
    }
    bool failed{};
    unsigned reported{};
};

// A nonblocking image request must not enter the retry backoff solely because the
// render thread has not published the latest GPU timeline value yet.
struct AcquireSlotPolicy {
    template <typename Progress>
    static bool Poll(Progress& progress, std::uint64_t tick) {
        if (progress.IsFree(tick)) {
            return true;
        }
        progress.Refresh();
        return progress.IsFree(tick);
    }
};

} // namespace Vulkan
