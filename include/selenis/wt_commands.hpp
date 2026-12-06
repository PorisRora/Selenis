// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace selenis {
class AudioService;
inline constexpr std::size_t maximum_automode_sync_name_bytes = 256;
inline constexpr std::size_t maximum_automode_sync_slots = 256;
inline constexpr std::size_t maximum_automode_sync_bytes = 64 * 1024;

// Wt is a title filter, not a native tag. This module owns only the audited
// automode state dependency; it does not register wt or complete text/glyphs.
struct AutomodeCommandRequest {
    bool allow = true;
    std::optional<bool> stop_by_click;
    std::optional<bool> stop_by_stop;
    // Missing syncse preserves state; present empty String prepares one empty
    // name. Ordered names are owned, including duplicates and empty slots.
    std::optional<std::vector<std::string>> sync_se_names{};
};
struct AutomodeCommandState {
    bool allow = false;
    bool active = false;
    bool stop_by_click = true;
    bool stop_by_stop = true;
    // Copy/reset/checkpoint owners keep Strings, never captured audio handles.
    std::vector<std::string> sync_se_names{};
};
struct AutomodeWaitContext {
    // Supplied by real wait owners. These correspond to the observed reason
    // group and separate gate; they are not a native memory layout or clock.
    bool primary_reason = false;
    bool additional_reason = false;
};
enum class AutomodeTransition { unchanged, enabled, disabled };
struct AutomodeCommandEffects {
    AutomodeTransition transition = AutomodeTransition::unchanged;
    std::optional<std::int32_t> status_value;
    bool permission_denied = false;
    bool clear_deadline = false;
    bool disable_touch_hold_requested = false;
    bool disable_icon_requested = false;
    bool update_icon_requested = false;
};

// Resolved bounded ingress with existing validate_tag limits. Complete String
// "0" is false; missing allow is true; missing stop policies preserve state.
// Only syncse configures synchronization. Unknown fields (including sync) are
// ignored; explicit layer/icon configuration is still unsupported.
AutomodeCommandRequest parse_automode_command(const ScriptTag& tag);

// Serial value APIs: callers own their thread and forbid mutation reentry.
// Runtime owns variable/event/timer/input/icon effects and publication.
AutomodeCommandEffects set_automode_mode(AutomodeCommandState& state,
    bool enabled, bool force, AutomodeWaitContext wait = {}) noexcept;
// Validate all replacement names before mutation. Copy overload stages any
// allocations; rvalue overload consumes the request by nonallocating swap.
// Both can throw on invalid limits/bytes; neither publishes on failure.
AutomodeCommandEffects apply_automode_command(AutomodeCommandState& state,
    const AutomodeCommandRequest& request, AutomodeWaitContext wait = {});
AutomodeCommandEffects apply_automode_command(AutomodeCommandState& state,
    AutomodeCommandRequest&& request, AutomodeWaitContext wait = {});
AutomodeCommandEffects execute_automode_command(AutomodeCommandState& state,
    const ScriptTag& tag, AutomodeWaitContext wait = {});

// Read-only live named-SE query on AudioService's owner thread, under the
// caller's serial guard. First playing==1 blocks; absent/stale/loop2 continue.
// Empty vector performs zero AudioService queries. No default-channel fallback,
// PCM reads, completion pump, mode activation, status change or deadline here.
bool automode_sync_ready(const AutomodeCommandState& state, const AudioService& audio);
}
