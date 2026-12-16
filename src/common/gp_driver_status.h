// Licensed under GPLv2 or any later version
#pragma once

#include <mutex>
#include <string>
#include <utility>

namespace Common::GpuDriverStatus {

// Only Vulkan device initialization publishes these strings. Do not keep device
// handles after the game exits or create another Vulkan instance for the UI.
inline std::mutex mutex;
inline std::string last_device;

inline void Set(std::string details) {
    std::scoped_lock lock{mutex};
    last_device = std::move(details);
}

inline std::string Get() {
    std::scoped_lock lock{mutex};
    return last_device;
}

} // namespace Common::GpuDriverStatus
