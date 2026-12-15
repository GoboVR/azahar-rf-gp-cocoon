// Licensed under GPLv2 or any later version
#pragma once

#ifdef GP_PERFLAB
#include <chrono>
#include <cstdint>

namespace Common::PerfLab {
using Clock = std::chrono::steady_clock;

// Count synchronous IOFile calls on the emulation thread only. The logger
// and shader cache workers must not contribute to the emulation frame.
struct FrameIO {
    bool tracking{};
    bool paused{};
    std::int64_t calls{}, micros{}, peak{};
};
inline thread_local FrameIO io;

struct FileTimer {
    const Clock::time_point start = io.tracking ? Clock::now() : Clock::time_point{};
    ~FileTimer() {
        if (!io.tracking || start == Clock::time_point{}) {
            return;
        }
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                            Clock::now() - start).count();
        ++io.calls;
        io.micros += us;
        if (us > io.peak) {
            io.peak = us;
        }
    }
};
} // namespace Common::PerfLab
#endif
