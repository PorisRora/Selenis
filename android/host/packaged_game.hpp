// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "selenis/system_configuration.hpp"
#include <filesystem>
#include <map>
#include <vector>

namespace selenis {

struct PackagedGame {
    std::filesystem::path directory;
    std::filesystem::path emote_directory;
    std::vector<std::filesystem::path> packs;
    std::shared_ptr<const Resources> resources;
    SystemConfigurationOptions startup;
    SystemIniConfiguration display;
    std::string boot;
};

// Mounts only immutable original resources. Storage is supplied separately.
PackagedGame open_packaged_game(const std::filesystem::path& directory,
                               std::string_view preferred_section,
                               std::vector<std::filesystem::path> extra_packs = {},
                               const std::map<std::string, int>& document_packs = {});

} // namespace selenis
