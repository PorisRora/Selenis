// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <string>
#include <string_view>

namespace selenis {
// Scoped to synchronous command execution, never retained by a worker. The
// component APIs remain strict outside a gameplay Runtime invocation. Nested
// Runtime calls restore the caller's policy, including exceptional exits.
inline thread_local bool command_log_and_return = false;
class CommandPolicyScope {
    bool previous_;
public:
    explicit CommandPolicyScope(bool tolerant) noexcept
        : previous_(command_log_and_return) { command_log_and_return = tolerant; }
    ~CommandPolicyScope() { command_log_and_return = previous_; }
    CommandPolicyScope(const CommandPolicyScope&) = delete;
    CommandPolicyScope& operator=(const CommandPolicyScope&) = delete;
};
inline double command_atof(std::string_view text) {
    const double value = std::strtod(std::string(text).c_str(), nullptr);
    return std::isfinite(value) ? std::clamp(value, -1000000.0, 1000000.0) : 0.0;
}
inline std::int32_t command_atoi(std::string_view text) {
    const auto value = std::strtoll(std::string(text).c_str(), nullptr, 10);
    return static_cast<std::int32_t>(std::clamp(value, static_cast<long long>(INT32_MIN), static_cast<long long>(INT32_MAX)));
}
}
