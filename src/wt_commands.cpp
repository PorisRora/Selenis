// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/command_policy.hpp"
#include "selenis/wt_commands.hpp"
#include "selenis/audio.hpp"
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

namespace selenis {
namespace {
void validate_sync_name(std::string_view name) {
    if (name.size() > maximum_automode_sync_name_bytes)
        throw std::length_error("automode syncse name exceeds 256 bytes");
    for (unsigned char byte : name)
        if (byte < 0x20 || byte > 0x7e)
            throw std::invalid_argument("automode syncse names require printable ASCII without NUL");
}
void validate_sync_names(const std::vector<std::string>& names) {
    if (names.size() > maximum_automode_sync_slots)
        throw std::length_error("automode syncse exceeds 256 slots");
    std::size_t bytes = 0;
    for (const auto& name : names) {
        validate_sync_name(name);
        if (name.size() > maximum_automode_sync_bytes - bytes)
            throw std::length_error("automode syncse payload exceeds 64 KiB");
        bytes += name.size();
    }
}
std::vector<std::string> prepare_sync_names(std::string_view value) {
    std::size_t count = 0, bytes = 0, start = 0;
    for (;;) {
        const auto end = value.find(',', start);
        const auto length = (end == value.npos ? value.size() : end) - start;
        validate_sync_name(value.substr(start, length));
        if (++count > maximum_automode_sync_slots)
            throw std::length_error("automode syncse exceeds 256 slots");
        if (length > maximum_automode_sync_bytes - bytes)
            throw std::length_error("automode syncse payload exceeds 64 KiB");
        bytes += length;
        if (end == value.npos) break;
        start = end + 1;
    }
    std::vector<std::string> names;
    names.reserve(count);
    start = 0;
    for (;;) {
        const auto end = value.find(',', start);
        names.emplace_back(value.substr(start, (end == value.npos ? value.size() : end) - start));
        if (end == value.npos) break;
        start = end + 1;
    }
    return names;
}
AutomodeCommandEffects commit_automode_command(AutomodeCommandState& state,
    AutomodeCommandRequest& prepared, AutomodeWaitContext wait) noexcept {
    static_assert(noexcept(state.sync_se_names.swap(*prepared.sync_se_names))
        && std::is_nothrow_destructible_v<AutomodeCommandRequest>,
        "automode publication and staged cleanup must not throw");
    if (prepared.sync_se_names) state.sync_se_names.swap(*prepared.sync_se_names);
    if (prepared.stop_by_click) state.stop_by_click = *prepared.stop_by_click;
    if (prepared.stop_by_stop) state.stop_by_stop = *prepared.stop_by_stop;
    AutomodeCommandEffects effects;
    if (!prepared.allow) {
        effects = set_automode_mode(state, false, false, wait);
        effects.disable_touch_hold_requested = true;
    }
    state.allow = prepared.allow;
    // Explicit layer remains rejected; native missing-layer handling still
    // requires the real contextual icon consumer in Runtime.
    effects.disable_icon_requested = true;
    return effects;
}
}

AutomodeCommandRequest parse_automode_command(const ScriptTag& tag) {
    if (tag.name != "automode")
        throw std::invalid_argument("expected native automode tag; wt requires a title filter");
    validate_tag(tag);
    if (tag.parameters.count("layer") && !command_log_and_return)
        throw std::runtime_error("automode layer/icon consumer is unsupported");
    AutomodeCommandRequest request;
    const auto allow = tag.parameters.find("allow");
    if (allow != tag.parameters.end()) request.allow = allow->second != "0";
    const auto click = tag.parameters.find("stopbyclick");
    if (click != tag.parameters.end()) request.stop_by_click = click->second != "0";
    const auto stop = tag.parameters.find("stopbystop");
    if (stop != tag.parameters.end()) request.stop_by_stop = stop->second != "0";
    const auto sync = tag.parameters.find("syncse");
    if (sync != tag.parameters.end()) request.sync_se_names = prepare_sync_names(sync->second);
    return request;
}

AutomodeCommandEffects set_automode_mode(AutomodeCommandState& state,
    bool enabled, bool force, AutomodeWaitContext wait) noexcept {
    AutomodeCommandEffects effects;
    if (enabled && !force && !state.allow) {
        effects.permission_denied = true;
        return effects;
    }
    if (enabled == state.active) return effects;
    state.active = enabled;
    effects.transition = enabled ? AutomodeTransition::enabled : AutomodeTransition::disabled;
    effects.status_value = enabled ? 1 : 0;
    effects.update_icon_requested = true;
    effects.clear_deadline = !enabled && !wait.primary_reason && !wait.additional_reason;
    return effects;
}

AutomodeCommandEffects apply_automode_command(AutomodeCommandState& state,
    const AutomodeCommandRequest& request, AutomodeWaitContext wait) {
    if (request.sync_se_names) validate_sync_names(*request.sync_se_names);
    auto prepared = request;
    return commit_automode_command(state, prepared, wait);
}
AutomodeCommandEffects apply_automode_command(AutomodeCommandState& state,
    AutomodeCommandRequest&& request, AutomodeWaitContext wait) {
    if (request.sync_se_names) validate_sync_names(*request.sync_se_names);
    return commit_automode_command(state, request, wait);
}
AutomodeCommandEffects execute_automode_command(AutomodeCommandState& state,
    const ScriptTag& tag, AutomodeWaitContext wait) {
    auto request = parse_automode_command(tag);
    return apply_automode_command(state, std::move(request), wait);
}

bool automode_sync_ready(const AutomodeCommandState& state, const AudioService& audio) {
    validate_sync_names(state.sync_se_names);
    for (const auto& name : state.sync_se_names) {
        const auto handle = audio.handle(name);
        if (handle && audio.info(*handle).playing == 1) return false;
    }
    return true;
}
}
