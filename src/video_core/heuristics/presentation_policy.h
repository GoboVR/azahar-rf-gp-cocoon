// Licensed under GPLv3 or any later version
#pragma once

#include <atomic>
#include <cstdint>

namespace VideoCore {

// The compositor observes applied swaps and display writes in queue order. Both
// windows use the same decision, independent of CPU-side frame statistics.
class PresentationPolicy {
public:
    struct Thresholds {
        /// Preserve the renderer's six-VBlank fallback for untracked framebuffer writes.
        static constexpr unsigned MAX_UNCHANGED_VBLANKS = 6;
    };

    // Treat a transfer as payload bytes split across rows. Find the first row
    // that can reach the screen in constant time, excluding gaps and unused tail.
    static bool Overlaps(std::uint64_t start, std::uint64_t bytes, std::uint64_t screen,
                         std::uint64_t size, std::uint64_t row = 0, std::uint64_t gap = 0) {
        if (!bytes || !size || start >= screen + size)
            return false;
        if (!gap)
            return screen < start + bytes;
        if (!row)
            return false;
        const auto offset = screen > start ? screen - start : 0;
        const auto pitch = row + gap;
        const auto index = offset / pitch + (offset % pitch >= row);
        return index * row + (offset % pitch < row ? offset % pitch : 0) < bytes &&
               start + index * pitch < screen + size;
    }

    void Reset() {
        unchanged = 0;
        NotifyChange();
    }
    void NotifyChange() {
        changed.store(true, std::memory_order_relaxed);
    }
    bool ShouldPresent(bool skip_duplicates, bool layout_changed, bool requested) {
        // A surface replacement can arrive from the Android UI thread.
        if (changed.exchange(false, std::memory_order_relaxed)) {
            unchanged = 0;
            return true;
        }
        if (unchanged < Thresholds::MAX_UNCHANGED_VBLANKS)
            ++unchanged;
        return layout_changed || requested ||
               (!skip_duplicates && unchanged >= Thresholds::MAX_UNCHANGED_VBLANKS);
    }

private:
    unsigned unchanged{};
    std::atomic_bool changed{true};
};

} // namespace VideoCore
