// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/resources.hpp"
#include <set>

namespace selenis {
// Read-only preflight for an Android launch. The caller supplies the same
// mounted resources and resolved system.ini BOOT that the player would use.
struct GameInspection {
    bool can_launch = false;
    std::string status = "blocked_invalid_mount";
    std::string framework = "unknown";
    std::string script_os_mode = "none";
    std::optional<std::string> entry;
    std::size_t pack_count = 0;
    bool has_emote = false;
    std::set<std::string> languages, windows, android, other_platforms;
    std::set<std::string> missing_required, missing_languages;
    std::string reason_code = "INVALID_MOUNT";
    std::string detail = "The game resources could not be mounted.";
    std::string json() const;
};

GameInspection inspect_android_game(const Resources& resources, std::string_view boot,
                                    std::size_t pack_count, bool probe_emote = true);

struct SystemIniConfiguration;
// Also check the configuration actually selected by the Android mount. The
// archive-only probe above stays available to tools with no host profile.
GameInspection inspect_android_launch(const Resources& resources, std::string_view boot,
                                      std::size_t pack_count, const SystemIniConfiguration& configuration,
                                      bool probe_emote = true);
}
