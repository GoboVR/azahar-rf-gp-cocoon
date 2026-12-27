// Licensed under GPLv3 or any later version.
#pragma once

namespace RFCompat {
// Written only at game startup, before launching the GPU threads.
inline bool keep_twin_draws{};
inline bool keep_all_draws{};
inline bool precise_shader_math{};

inline bool KeepDraws() {
    return keep_all_draws;
}

inline bool KeepTwin() {
    return keep_twin_draws || keep_all_draws;
}
} // namespace RFCompat
