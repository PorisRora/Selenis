// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include <cstdint>

namespace selenis {
enum class MouseCommandProfile { none, android_arm64_rev3294 };

// Actual scalar configuration; the embedding supplies its initial value.
// This is not cursor visibility, a pointer position or a timer.
struct MouseCommandState {
    std::int32_t autohide;
};
enum class MouseCommandDisposition { autohide_absent, autohide_stored };

// Expanded input only. The audited profile consumes exactly "autohide";
// missing preserves state, present uses bounded ASCII C-prefix atoi policy.
// Other bounded fields are unconsumed in this Android handler. No window,
// cursor, input, script status, clock or platform provider is accessed.
// Unsupported profiles and project validation/conversion errors do not publish.
MouseCommandDisposition consume_mouse_command(
    const ScriptTag& expanded_block, MouseCommandState& state,
    MouseCommandProfile profile);
}
