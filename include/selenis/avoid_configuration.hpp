// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include <cstdint>
#include <string>
#include <thread>

namespace selenis {
struct AvoidConfigurationState {
    std::string file;
    std::int32_t windowbutton = 0;
};
// Final expanded avoid tag only. Own the entire file String under validate_tag
// bounds; do not normalize, truncate at NUL, or validate it as an IO path here.
// windowbutton uses lifecycle_int32_prefix; missing fields replace with empty/0.
// Unknown fields reject. This prepares configuration, never activation or IO.
AvoidConfigurationState prepare_avoid_configuration(const ScriptTag& final_tag);

// Serial instance owner. Configuration is independent of a future Runtime
// active flag, role15/16 consumer, overlay, drag/mute gates and checkpoints.
class AvoidConfiguration final {
public:
    AvoidConfiguration();
    AvoidConfiguration(const AvoidConfiguration&) = delete;
    AvoidConfiguration& operator=(const AvoidConfiguration&) = delete;
    AvoidConfiguration(AvoidConfiguration&&) = delete;
    AvoidConfiguration& operator=(AvoidConfiguration&&) = delete;
    // Validation/allocation precedes nonthrowing whole-value publication.
    // Failures/reentrant mutations retain the previously published state.
    void configure(const ScriptTag& final_tag);
    // Borrowed live state, read only on the constructor thread; it is not a
    // snapshot and may change on a later successful configure. Reads during
    // staged allocation see the previous published state.
    const AvoidConfigurationState& configuration() const;
    bool can_swap(const AvoidConfiguration& other) const noexcept;
    void swap(AvoidConfiguration& other) noexcept;
private:
    void require_owner() const;
    const std::thread::id owner_;
    AvoidConfigurationState state_;
    bool mutating_ = false;
};
}
