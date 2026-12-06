// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include <cstdint>
#include <optional>

namespace selenis {
struct SkipCommandRequest {
    bool allow = true;
    std::optional<bool> unread;
};

// Constructor defaults observed in the pinned Android ARM64 Rev3294 ELF.
// The ordinary skip flags are independent of the debugSkip target.
struct SkipCommandState {
    bool allow = true;
    bool unread = false;
    bool command_skip = false;
    bool control_skip = false;
};

struct SkipCommandEffects {
    bool command_skip_stopped = false;
    bool control_skip_stopped = false;
};

// Parse an already converted/evaluated tag from a bounded command ingress.
// Only the complete string "0" is false. Unknown fields are ignored. Raw
// ingress validation is separate: do not validate generated dollar prefixes.
SkipCommandRequest parse_skip_command(const ScriptTag& tag);

// Pure state commit. Returned stops need real variable/event consumers in
// Runtime; this helper does not reproduce native callback timing or reentry.
SkipCommandEffects apply_skip_command(SkipCommandState& state,
                                      const SkipCommandRequest& request) noexcept;
SkipCommandEffects execute_skip_command(SkipCommandState& state,
                                        const ScriptTag& tag);

// Ordinary skip gate shared by the observed native wait/input consumers.
// A debugSkip target is a separate condition, supplied by its actual owner.
bool ordinary_skip_active(const SkipCommandState& state) noexcept;

// Call only after native wait input has converted to 2. The actual debug
// target is supplied separately; allow=false does not mask a nonzero target.
// A true result means return before creating/changing the wait, not release
// an existing scheduler wait. Other input modes and UI effects are excluded.
bool should_bypass_input_two_wait(const SkipCommandState& state,
                                 std::int32_t debug_target) noexcept;
}
