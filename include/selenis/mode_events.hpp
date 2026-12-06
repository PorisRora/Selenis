// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include "key_events.hpp"
#include <array>
#include <optional>
#include <thread>

namespace selenis {
enum class ModeEventSlot {
    automode_in, automode_out, command_skip_in, command_skip_out,
    control_skip_in, control_skip_out, hide_in, hide_out, backlog_in, backlog_out
};
enum class ModeEventKind { automode, command_skip, control_skip, hide, backlog };
enum class ModeEventResult { not_requested, unregistered, returned_false, returned_true };
struct ModeEventSnapshot { std::array<std::optional<ScriptTag>, 10> blocks; };

// Transition blocks share the same owning registration rules.
// Callers publish their real mode/status before dispatch through a protected owner.
class OwnedModeEvents {
public:
    OwnedModeEvents();
    OwnedModeEvents(const OwnedModeEvents&) = delete;
    OwnedModeEvents& operator=(const OwnedModeEvents&) = delete;
    bool handles(std::string_view command) const noexcept;
    void apply(const ScriptTag& expanded_block, std::string_view selected_script);
    ModeEventResult consume(ModeEventKind kind, bool previous, bool current,
                            key_events::EventDispatcher& dispatcher);
    std::optional<ScriptTag> inspect(ModeEventSlot slot) const;
    std::size_t byte_count() const;
    ModeEventSnapshot snapshot() const;
    void restore_snapshot(const ModeEventSnapshot& snapshot);
    // Owner identity/dispatch guard stay with each instance. Call only at the
    // serial idle publication point after validating the isolated candidate.
    void swap(OwnedModeEvents& other) noexcept;
private:
    void require_owner() const;
    std::thread::id owner_;
    std::array<std::optional<ScriptTag>, 10> blocks_;
    std::array<std::size_t, 10> bytes_{};
    bool dispatching_ = false;
};
}
