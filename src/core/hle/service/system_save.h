// Copyright Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

namespace Service {

// System modules access NAND directly, bypassing the FS service. Requesting a rollback
// stops guest execution but the caller still has to skip the host mutation.
[[nodiscard]] inline bool DeferSystemSaveWrite(auto& system) {
    if (!system.IsRunAheadSpeculating()) {
        return false;
    }
    system.NoteRunAheadSpeculationAbort();
    return true;
}

} // namespace Service
