// Copyright Azahar Emulator Project
// Licensed under GPLv3 or any later version

#pragma once

#include <array>
#include <string>
#include "common/common_types.h"

namespace FileUtil {

// One selected update and one DLC archive per running title. Only the content
// identity and role survive a restart. The live path belongs to this launch.
struct ExternalContent {
    std::string path;
    u64 identity{};
};

enum class ContentRole { Update, Dlc };
using ContentIds = std::array<u64, 2>;

void SetExternalContent(ContentRole role, const std::string& path, u64 identity);
ContentIds GetExternalContentIds();
bool MatchesExternalContent(const ContentIds& saved);

} // namespace FileUtil
