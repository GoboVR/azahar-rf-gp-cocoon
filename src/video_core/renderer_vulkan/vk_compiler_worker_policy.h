// Licensed under GPLv3 or any later version
#pragma once

#include <algorithm>
#include <cstdint>

namespace Vulkan {

// Fixed at pool construction. No scene or save-state data is retained.
struct CompilerWorkerPolicy {
    struct Thresholds {
        /// Preserve the original half-concurrency split for each background pool.
        static constexpr unsigned CORES_PER_WORKER = 2;
        /// Unknown CPU counts and single-core hosts still need a worker to drain each queue.
        static constexpr unsigned MIN_WORKERS = 1;
        /// Preserve the compiler cap on devices with at most 4 GiB of physical RAM.
        static constexpr std::uint64_t LOW_RAM_LIMIT = 4ULL << 30;
        /// Duo Lite limits simultaneous compiler allocations to two jobs per ordinary pool.
        static constexpr unsigned LOW_RAM_MAX_WORKERS = 2;
    };

    struct Decision {
        unsigned workers_per_pool;
        bool limited;
    };

    static constexpr Decision Resolve(unsigned concurrency, long pages, long page_bytes) {
        const auto normal = std::max(concurrency / Thresholds::CORES_PER_WORKER,
                                     Thresholds::MIN_WORKERS);
        const bool limited = normal > Thresholds::LOW_RAM_MAX_WORKERS && pages > 0 &&
                             page_bytes > 0 && static_cast<std::uint64_t>(pages) <=
                                                   Thresholds::LOW_RAM_LIMIT / page_bytes;
        return {limited ? Thresholds::LOW_RAM_MAX_WORKERS : normal, limited};
    }
};

} // namespace Vulkan
