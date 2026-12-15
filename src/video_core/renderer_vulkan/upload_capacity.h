// Licensed under GPLv3 or any later version
#pragma once

#include <atomic>
#include <cstdint>

namespace Vulkan::UploadCapacity {

// Only the initial texture transfer buffer changes. Do not cap GrowTransfer or
// alter buffers referenced by persistent vertex bindings or texel views.
constexpr std::uint64_t Resolve(int mib) {
    return std::uint64_t{1024} * 1024 * (mib == 128 || mib == 256 ? mib : 512);
}

inline std::atomic<int> initial_mib{512};

} // namespace Vulkan::UploadCapacity
