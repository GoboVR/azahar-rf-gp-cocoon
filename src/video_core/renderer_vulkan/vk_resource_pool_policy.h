// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include "common/common_types.h"

namespace Vulkan {

struct ResourcePoolPolicy {
    // The caller holds the pool and supplies the completion value after a refresh.
    template <typename Refresh>
    static std::optional<std::size_t> FindFree(std::span<const u64> ticks, std::size_t hint,
                                               u64 known, Refresh refresh) {
        const auto search = [ticks](std::size_t begin, std::size_t end,
                                    u64 completed) -> std::optional<std::size_t> {
            for (std::size_t i = begin; i < end; ++i) {
                if (ticks[i] <= completed) {
                    return i;
                }
            }
            return std::nullopt;
        };
        if (auto ready = search(hint, ticks.size(), known)) {
            return ready;
        }
        const u64 updated = refresh();
        if (updated > known) {
            if (auto ready = search(hint, ticks.size(), updated)) {
                return ready;
            }
        }
        return search(0, hint, updated);
    }

    enum class Allocation { Success, Exhausted, Failed };

    // An empty pool must fit the requested batch. Creating more identical
    // pools after a fresh one failed cannot make progress.
    template <typename Attempt>
    static bool AllocateBatch(std::size_t existing, Attempt attempt) {
        for (std::size_t i = 0; i <= existing; ++i) {
            const auto result = attempt(i);
            if (result != Allocation::Exhausted) {
                return result == Allocation::Success;
            }
        }
        return false;
    }
};

} // namespace Vulkan
