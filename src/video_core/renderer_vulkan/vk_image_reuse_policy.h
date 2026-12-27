// Licensed under GPLv2 or any later version
#pragma once

#include <algorithm>
#include "video_core/renderer_vulkan/image_pool_policy.h"

namespace Vulkan {

// Only predict an image creation flag. Whether to read in place remains a draw decision.
class InputAttachmentPolicy {
public:
    struct Thresholds {
        /// Keep one recent target per screen, evicting the least recently read.
        static constexpr unsigned CAPACITY = 2;
        /// Match the existing read-in-place lifetime in RasterizerVulkan (in VBlanks).
        static constexpr unsigned LIFETIME = 300;
    };

    struct Key {
        unsigned addr, width, height, stride, format;
        bool tiled;
        bool operator==(const Key&) const = default;
    };

    void Reset() {
        *this = {};
    }

    void TickFrame() {
        for (auto& entry : recent) {
            if (entry.remaining) {
                --entry.remaining;
            }
        }
    }

    void Note(Key key) {
        if (recent[0].key != key) {
            recent[1] = recent[0];
        }
        recent[0] = {key, Thresholds::LIFETIME};
    }

    bool Wants(Key key, bool eligible) const {
        return eligible && std::ranges::any_of(recent, [&](const auto& entry) {
            return entry.remaining && entry.key == key;
        });
    }

private:
    struct Entry {
        Key key{};
        unsigned remaining{};
    };
    Entry recent[Thresholds::CAPACITY]{};
};

class ImageReusePolicy {
    using Size = ImagePoolPolicy::Size;
    using Time = ImagePoolPolicy::Time;

public:
    struct Thresholds {
        /// Repeated 10,232 KiB requests were about 2.34 s apart. Bridge one such gap.
        static constexpr auto BURST = std::chrono::seconds{3};
    };

    // Vulkan alignments are powers of two. A failed fit rules out at least as large
    // and strictly aligned requests until a free invalidates the miss.
    static constexpr bool CannotFit(Size available, Size miss_size, Size miss_alignment,
                                    Size size, Size alignment) {
        return size > available ||
               (miss_size && size >= miss_size && alignment >= miss_alignment);
    }

    // Keep the normal byte reserve. When it is met, prefetch only if no
    // block can serve even one more large target. No VMA queries under the lock.
    static bool NeedsBlock(const auto& blocks, Size available, Size size, Size alignment,
                           bool compact, Size capacity = ImagePoolPolicy::BlockBytes) {
        using namespace ImagePoolPolicy;
        if (available < Reserve(size, compact, capacity)) {
            return true;
        }
        return size > capacity / 4 &&
               std::ranges::all_of(blocks, [&](const auto& block) {
                   return CannotFit(capacity - block.used, block.miss_size,
                                    block.miss_alignment, size, alignment);
               });
    }

    // Only the first empty block in the release queue can receive a grace period.
    // Additional blocks are always returned first, even during the grace period.
    void Defer(Time now) {
        deadline = now + Thresholds::BURST;
    }

    struct Decision {
        bool defer;
        Time until;
    };

    Decision Release(Time now, std::size_t queued, bool growing) const {
        return {queued == 1 && !growing && now < deadline, deadline};
    }

    void Reset() {
        deadline = {};
    }

private:
    Time deadline{};
};

} // namespace Vulkan
