// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>

namespace selenis {
// Original project state; initial values are supplied by the embedding runtime.
struct DebugCommandState {
    std::int32_t mode = 0;
    std::int32_t level = 0;
};

// ASCII C-prefix atoi in the int32 domain. Overflow/16-KiB bounds are project policy.
std::int32_t lifecycle_int32_prefix(std::string_view value);

// Fields are already expanded by the caller. Missing fields preserve current state.
// Any server field is explicitly unsupported, before any mode/level change.
DebugCommandState parse_debug_command_fields(
    const DebugCommandState& current,
    const std::map<std::string, std::string>& fields);

bool debug_log_enabled(const DebugCommandState& state, std::int32_t message_level) noexcept;
using DebugLogSink = std::function<void(std::int32_t, std::string_view)>;
// Synchronously calls the supplied real sink only for an admitted message.
// Empty sinks are errors; this module does not install a Runtime log pipeline.
bool consume_debug_log(const DebugCommandState& state, std::int32_t message_level,
                       std::string_view message, const DebugLogSink& sink);
}
