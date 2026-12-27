// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <array>
#include "common/common_types.h"

namespace Pica {

// Owned by one accelerated draw. Checks can reject vertices independently, and
// only a completed run may be replayed. Never retain a guest pointer between draws.
template <typename Vertex>
class DrawVertexPolicy {
public:
    struct Thresholds {
        /// Texture bounds and blur checks inspect at most one quad (two triangles).
        static constexpr u32 MAX_SHARED_VERTICES = 6;
    };

    template <typename Produce, typename Inspect>
    bool Visit(u32 count, Produce&& produce, Inspect&& inspect) {
        if (ready == count && count != 0) {
            for (u32 i = 0; i < count; ++i) {
                if (!inspect(i, vertices[i]))
                    return false;
            }
            return true;
        }
        Reset();
        const bool share = count <= vertices.size();
        u32 written = 0;
        const bool complete = produce([&](u32 i, const Vertex& vertex) {
            if (i != written || i >= count || !inspect(i, vertex))
                return false;
            if (share)
                vertices[i] = vertex;
            ++written;
            return true;
        });
        if (share && complete && written == count)
            ready = count;
        return complete && written == count;
    }

    void Reset() {
        ready = 0;
    }

private:
    std::array<Vertex, Thresholds::MAX_SHARED_VERTICES> vertices;
    u32 ready{};
};

} // namespace Pica
