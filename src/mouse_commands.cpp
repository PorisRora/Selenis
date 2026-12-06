// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/mouse_commands.hpp"
#include "selenis/lifecycle_commands.hpp"
#include <stdexcept>

namespace selenis {
MouseCommandDisposition consume_mouse_command(
    const ScriptTag& block, MouseCommandState& state, MouseCommandProfile profile) {
    if (block.name != "mouse")
        throw std::invalid_argument("mouse consumer requires its actual command name");
    if (profile != MouseCommandProfile::android_arm64_rev3294)
        throw std::invalid_argument("mouse requires the audited Android ARM64 Rev3294 command profile");
    validate_tag(block);
    const auto autohide = block.parameters.find("autohide");
    if (autohide == block.parameters.end()) return MouseCommandDisposition::autohide_absent;
    const auto next = lifecycle_int32_prefix(autohide->second);
    state.autohide = next;
    return MouseCommandDisposition::autohide_stored;
}
}
