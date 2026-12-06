// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include "skip_commands.hpp"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace selenis {
inline constexpr std::size_t maximum_exec_field_bytes = 16 * 1024;
inline constexpr std::size_t maximum_exec_source_bytes = 1024;

enum class ExecAction { ignored, automode, command_skip, rclick, hide, backlog };
struct ExecCommandContext {
    // The raw activity flag, independent of permission and control-skip.
    bool command_skip = false;
};
struct ExecCommandRequest {
    ExecAction action = ExecAction::ignored;
    // Only mode actions consume these fields; both always use force=true.
    bool enabled = false;
    bool force = false;
    std::string source;
    std::int32_t line = -1;
};

// Final expanded tag, after the ordinary outer command filter. No evaluation,
// generic tag forwarding, FIFO insertion, or input block mutation. Context is
// required because missing mode for skip toggles the current raw activity flag.
ExecCommandRequest parse_exec_command(const ScriptTag& tag, ExecCommandContext context);

using ExecCommandCallback = std::function<void(const ExecCommandRequest&)>;
// Known actions require a real consumer, called synchronously once. Menus need
// their separate pending/status/frame owner, or the consumer must reject them.
// Returns whether the callback ran, never whether a menu/display completed.
// A statically evidenced missing/unknown command is ignored without a callback.
bool dispatch_exec_command(const ExecCommandRequest& request, const ExecCommandCallback& consume);

struct ExecMenuTransition {
    ExecAction action = ExecAction::ignored;
    std::int32_t previous_status = 0;
    std::uint32_t requested_at = 0;
    bool previous_touch_hold = false;
};
// The admitted ordinary menu branch retains the caller's status and time before
// Runtime publishes status4/hold=false and replaces the real wait timer. The
// forced menu flag survives timer expiry until its ordinary checkpoint; status14
// and unsupported menu types stay absent.
ExecMenuTransition prepare_exec_menu_transition(const ExecCommandRequest& request,
    std::int32_t previous_status, std::uint64_t now, bool previous_touch_hold);

enum class CommandSkipTransition { unchanged, enabled, disabled };
struct CommandSkipModeEffects {
    CommandSkipTransition transition = CommandSkipTransition::unchanged;
    std::optional<std::int32_t> status_value;
    bool permission_denied = false;
};
// Owned state transition corresponding to the audited SetCommandSkip(bool,
// bool) boundary. Status and configured transition events need real consumers;
// ordinary allow/unread/control-skip and display/input state are preserved.
CommandSkipModeEffects set_command_skip_mode(SkipCommandState& state,
                                             bool enabled, bool force) noexcept;
}
