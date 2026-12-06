// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/skip_commands.hpp"
#include <stdexcept>

namespace selenis {
SkipCommandRequest parse_skip_command(const ScriptTag& tag) {
    if (tag.name != "skip") throw std::invalid_argument("expected native skip tag");
    SkipCommandRequest request;
    const auto allow = tag.parameters.find("allow");
    if (allow != tag.parameters.end()) request.allow = allow->second != "0";
    const auto unread = tag.parameters.find("unread");
    if (unread != tag.parameters.end()) request.unread = unread->second != "0";
    return request;
}

SkipCommandEffects apply_skip_command(SkipCommandState& state,
                                      const SkipCommandRequest& request) noexcept {
    SkipCommandEffects effects;
    if (!request.allow) {
        effects.command_skip_stopped = state.command_skip;
        effects.control_skip_stopped = state.control_skip;
        state.command_skip = false;
        state.control_skip = false;
    }
    state.allow = request.allow;
    if (request.unread) state.unread = *request.unread;
    return effects;
}

SkipCommandEffects execute_skip_command(SkipCommandState& state,
                                        const ScriptTag& tag) {
    const auto request = parse_skip_command(tag);
    return apply_skip_command(state, request);
}

bool ordinary_skip_active(const SkipCommandState& state) noexcept {
    return state.allow && (state.command_skip || state.control_skip);
}

bool should_bypass_input_two_wait(const SkipCommandState& state,
                                 std::int32_t debug_target) noexcept {
    return ordinary_skip_active(state) || debug_target != 0;
}
}
