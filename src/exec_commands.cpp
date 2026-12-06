// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/exec_commands.hpp"
#include <limits>
#include <stdexcept>

namespace selenis {
namespace {
void validate_source(const std::string& source, std::int32_t line) {
    if (source.size() > maximum_exec_source_bytes || source.find('\0') != source.npos || line < -1)
        throw std::invalid_argument("invalid exec project source/line");
}
void validate_field(const std::string& value) {
    if (value.size() > maximum_exec_field_bytes)
        throw std::length_error("exec consumed field exceeds project 16-KiB bound");
}
void validate_request(const ExecCommandRequest& request) {
    validate_source(request.source, request.line);
    switch (request.action) {
    case ExecAction::automode:
    case ExecAction::command_skip:
        if (!request.force) throw std::invalid_argument("native exec mode request requires force=true");
        return;
    case ExecAction::ignored:
    case ExecAction::rclick:
    case ExecAction::hide:
    case ExecAction::backlog:
        if (request.enabled || request.force)
            throw std::invalid_argument("exec non-mode request has unexpected mode controls");
        return;
    }
    throw std::invalid_argument("invalid exec action");
}
}

ExecCommandRequest parse_exec_command(const ScriptTag& tag, ExecCommandContext context) {
    if (tag.name != "exec") throw std::invalid_argument("expected native exec tag");
    validate_source(tag.source, tag.line);
    ExecCommandRequest request;
    request.source = tag.source;
    request.line = tag.line;
    const auto command = tag.parameters.find("command");
    if (command == tag.parameters.end()) return request;
    validate_field(command->second);
    const auto& name = command->second;
    if (name == "automode") request.action = ExecAction::automode;
    else if (name == "skip") request.action = ExecAction::command_skip;
    else if (name == "rclick") request.action = ExecAction::rclick;
    else if (name == "hide") request.action = ExecAction::hide;
    else if (name == "backlog") request.action = ExecAction::backlog;
    else return request;
    if (request.action == ExecAction::automode || request.action == ExecAction::command_skip) {
        request.force = true;
        const auto mode = tag.parameters.find("mode");
        if (mode == tag.parameters.end())
            request.enabled = request.action == ExecAction::automode || !context.command_skip;
        else {
            validate_field(mode->second);
            request.enabled = mode->second != "0";
        }
    }
    return request;
}

bool dispatch_exec_command(const ExecCommandRequest& request, const ExecCommandCallback& consume) {
    validate_request(request);
    if (request.action == ExecAction::ignored) return false;
    if (!consume) throw std::invalid_argument("exec action requires an explicit downstream consumer");
    consume(request);
    return true;
}
ExecMenuTransition prepare_exec_menu_transition(const ExecCommandRequest& request,
    std::int32_t previous_status, std::uint64_t now, bool previous_touch_hold) {
    validate_request(request);
    if (request.action != ExecAction::hide && request.action != ExecAction::backlog)
        throw std::invalid_argument("exec menu transition requires hide or backlog");
    if (previous_status != 0 && previous_status != 1 && previous_status != 3 && previous_status != 4)
        throw std::logic_error("exec menu transition requires an ordinary resident script state");
    if (now > std::numeric_limits<std::uint32_t>::max())
        throw std::out_of_range("exec menu clock requires the admitted nonwrapping uint32 domain");
    return {request.action, previous_status, static_cast<std::uint32_t>(now), previous_touch_hold};
}

CommandSkipModeEffects set_command_skip_mode(SkipCommandState& state,
                                             bool enabled, bool force) noexcept {
    CommandSkipModeEffects effects;
    if (enabled && !force && !state.allow) {
        effects.permission_denied = true;
        return effects;
    }
    if (enabled == state.command_skip) return effects;
    state.command_skip = enabled;
    effects.transition = enabled ? CommandSkipTransition::enabled : CommandSkipTransition::disabled;
    effects.status_value = enabled ? 1 : 0;
    return effects;
}
}
