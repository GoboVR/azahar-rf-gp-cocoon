// Licensed under GPLv3 or any later version
#pragma once

#include <string>
#include "common/common_paths.h"
#include "common/file_util.h"

namespace AppStorage {

// Set once before Android opens its first user tree. Other frontends and the
// original package retain their existing directories.
inline std::string profile;

inline std::string ConfigDir() {
    const auto& root = FileUtil::GetUserPath(FileUtil::UserPath::ConfigDir);
    return profile.empty() ? root : root + profile + DIR_SEP;
}

inline std::string ScopedName(const char* name) {
    return profile.empty() ? name : std::string{name} + "." + profile;
}

inline std::string JitDir() {
    return FileUtil::GetUserPath(FileUtil::UserPath::CacheDir) + ScopedName("jit") + DIR_SEP;
}

inline std::string VulkanDir() {
#ifdef GP_PERFLAB
    constexpr auto name = "vulkan-perflab2";
#else
    constexpr auto name = "vulkan";
#endif
    return FileUtil::GetUserPath(FileUtil::UserPath::ShaderDir) + ScopedName(name) + DIR_SEP;
}

} // namespace AppStorage
