// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/command_policy.hpp"
#include "selenis/avoid_configuration.hpp"
#include "selenis/lifecycle_commands.hpp"
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace selenis {
AvoidConfigurationState prepare_avoid_configuration(const ScriptTag& tag) {
    if (tag.name != "avoid")
        throw std::invalid_argument("avoid configuration requires the actual avoid tag");
    validate_tag(tag);
    for (const auto& field : tag.parameters)
        if (field.first != "file" && field.first != "windowbutton")
            { if (!command_log_and_return) throw std::invalid_argument("unsupported avoid configuration field"); }
    AvoidConfigurationState next;
    const auto button = tag.parameters.find("windowbutton");
    if (button != tag.parameters.end()) next.windowbutton = lifecycle_int32_prefix(button->second);
    const auto file = tag.parameters.find("file");
    if (file != tag.parameters.end()) next.file = file->second;
    return next;
}

AvoidConfiguration::AvoidConfiguration() : owner_(std::this_thread::get_id()) {}
void AvoidConfiguration::require_owner() const {
    if (std::this_thread::get_id() != owner_)
        throw std::logic_error("avoid configuration requires its constructor thread");
}
const AvoidConfigurationState& AvoidConfiguration::configuration() const {
    require_owner();
    return state_;
}
bool AvoidConfiguration::can_swap(const AvoidConfiguration& other) const noexcept {
    const auto current = std::this_thread::get_id();
    return owner_ == current && other.owner_ == current && !mutating_ && !other.mutating_;
}
void AvoidConfiguration::swap(AvoidConfiguration& other) noexcept {
    state_.file.swap(other.state_.file);
    std::swap(state_.windowbutton, other.state_.windowbutton);
}
void AvoidConfiguration::configure(const ScriptTag& tag) {
    require_owner();
    if (mutating_) throw std::logic_error("avoid configuration mutation is not reentrant");
    struct Mutation {
        bool& active;
        explicit Mutation(bool& flag) : active(flag) { active = true; }
        ~Mutation() { active = false; }
    } mutation(mutating_);
    auto next = prepare_avoid_configuration(tag);
    static_assert(noexcept(state_.file.swap(next.file))
                  && std::is_nothrow_destructible_v<AvoidConfigurationState>,
                  "avoid configuration publication and owned cleanup must not throw");
    state_.file.swap(next.file);
    state_.windowbutton = next.windowbutton;
}
}
