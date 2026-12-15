// Licensed under GPLv3 or any later version
#pragma once

#ifdef GP_PERFLAB
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <utility>

namespace VideoCore::PerfLab {

using Clock = std::chrono::steady_clock;
using Us = std::chrono::microseconds;
using Count = std::uint64_t;

struct Timing {
    Count calls{}, sum{}, longest{};
    void Add(Count us) {
        ++calls;
        sum += us;
        longest = std::max(longest, us);
    }
};

// The watches are ordered by submission tick. Use the cached completion
// value only, with no new query or wait. Include padding and unsubmitted work.
template <typename Watches>
Count PendingSpan(const Watches& watches, std::size_t count, Count end, Count completed) {
    const auto first = watches.begin();
    const auto next = std::upper_bound(first, first + count, completed,
                                       [](Count tick, const auto& w) { return tick < w.tick; });
    return next == first ? end : end - (next - 1)->upper_bound;
}

struct Window {
    Count index{}, elapsed_us{}, dropped{}, size{};
    std::array<Count, 240> frames{};
    Timing glsl, module, fragment, pipeline, wait;
    Count fs_hit{}, fs_miss{}, pl_hit{}, pl_miss{}, pl_fast{};
    Count upload_calls{}, upload_bytes{}, upload_max{}, upload_end{}, upload_capacity{};
    Count wraps{}, grows{}, upload_waits{}, upload_wait_us{}, last_frame{};
    Count upload_pending{};
    bool final{};
};

// Single Android renderer. Game swaps, rendering and shader workers can run
// on different threads. Never log or query the driver while holding this lock.
class Collector {
public:
    void Begin() {
        std::scoped_lock lock{mutex};
        window = {};
        previous = {};
        start = last = Clock::now();
        DrainLookups();
        active = true;
    }

    void Upload(Count bytes, Count end, Count capacity, bool wrap, bool grow,
                Count pending = 0) {
        std::scoped_lock lock{mutex};
        if (!active)
            return;
        ++window.upload_calls;
        window.upload_bytes += bytes;
        window.upload_max = std::max(window.upload_max, bytes);
        window.upload_end = std::max(window.upload_end, end);
        window.upload_capacity = std::max(window.upload_capacity, capacity);
        window.upload_pending = std::max(window.upload_pending, pending);
        window.wraps += wrap;
        window.grows += grow;
    }

    void UploadWait(Clock::duration duration) {
        std::scoped_lock lock{mutex};
        if (!active)
            return;
        ++window.upload_waits;
        window.upload_wait_us += std::chrono::duration_cast<Us>(duration).count();
    }

    void GameFrame(Count frame = 0) {
        std::scoped_lock lock{mutex};
        if (!active)
            return;
        const auto now = Clock::now();
        if (previous != Clock::time_point{}) {
            if (window.size < window.frames.size())
                window.frames[window.size++] = std::chrono::duration_cast<Us>(now - previous).count();
            else
                ++window.dropped;
        }
        previous = now;
        window.last_frame = frame;
    }

    void Record(Timing Window::*which, Clock::duration duration) {
        const auto us = std::chrono::duration_cast<Us>(duration).count();
        std::scoped_lock lock{mutex};
        if (active)
            (window.*which).Add(us);
    }

    void FragmentLookup(bool created) {
        (created ? fs_miss : fs_hit).fetch_add(1, std::memory_order_relaxed);
    }

    void PipelineLookup(bool created) {
        (created ? pl_miss : pl_hit).fetch_add(1, std::memory_order_relaxed);
    }

    void RecentPipelineHit() {
        pl_fast.fetch_add(1, std::memory_order_relaxed);
    }

    bool Sample(Window& out, bool finish = false) {
        std::scoped_lock lock{mutex};
        const auto now = Clock::now();
        if (!active || (!finish && now - last < std::chrono::seconds{1}))
            return false;
        last = now;
        DrainLookups();
        window.elapsed_us = std::chrono::duration_cast<Us>(now - start).count();
        window.final = finish;
        active = !finish;
        out = window;
        window = {};
        window.index = out.index + 1;
        return true;
    }

private:
    void DrainLookups() {
        window.fs_hit = fs_hit.exchange(0, std::memory_order_relaxed);
        window.fs_miss = fs_miss.exchange(0, std::memory_order_relaxed);
        window.pl_fast = pl_fast.exchange(0, std::memory_order_relaxed);
        window.pl_hit = pl_hit.exchange(0, std::memory_order_relaxed) + window.pl_fast;
        window.pl_miss = pl_miss.exchange(0, std::memory_order_relaxed);
    }

    std::mutex mutex;
    bool active{};
    Clock::time_point start{}, last{}, previous{};
    Window window;
    std::atomic<Count> fs_hit{}, fs_miss{}, pl_hit{}, pl_miss{}, pl_fast{};
};

inline Collector stats;

struct Timer {
    Timing Window::*metric;
    Clock::time_point start = Clock::now();
    ~Timer() {
        stats.Record(metric, Clock::now() - start);
    }
};

} // namespace VideoCore::PerfLab
#endif
