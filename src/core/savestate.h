// Copyright 2020-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <stdexcept>
#include <string>
#include <vector>
#include "common/common_types.h"

namespace Core {

struct SaveStateInfo {
    u32 slot;
    u64 time;
    // A nonzero token identifies the version shown by the Android save menu.
    u64 token = 0;
    bool unavailable = false;
    enum class ValidationStatus {
        OK,
        RevisionMismatch,
        BuildMismatch,
    } status;
    std::string build_name;
    std::string build_version;
    /// Bitmask of SaveStateCompatibilityPolicy::RiskFlags (0 = no known risk).
    u32 risk_flags = 0;
    /// Concise human-readable explanation of any active risk_flags (empty when risk_flags == 0).
    std::string warning_summary{};
};

// Real writable slots are 0 (quick) through 10. Old files numbered 11 are read-only.
// High bits select recovery files for an explicit load. They never reach a file name.
constexpr u32 SaveStateSlotCount = 11;
constexpr u32 StateBackup = 0x100;
constexpr u32 StatePrevious = 0x200;
constexpr bool ValidStateRequest(u32 request, bool saving) {
    if (saving) {
        return request < SaveStateSlotCount;
    }
    const u32 kind = request & ~0xffu;
    return (kind == 0 || kind == StateBackup || kind == StatePrevious) &&
           (request & 0xffu) <= SaveStateSlotCount;
}

struct StateBuildMismatch : std::runtime_error {
    using std::runtime_error::runtime_error;
};

std::vector<SaveStateInfo> ListSaveStates(u64 program_id, u64 movie_id,
                                          bool include_recovery = false, bool quick_only = false);

// Remove only the version explicitly selected, including an individual recovery copy.
bool DeleteSaveState(u64 program_id, u64 movie_id, u32 request, u64 expected);

} // namespace Core
