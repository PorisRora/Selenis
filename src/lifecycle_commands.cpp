// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/lifecycle_commands.hpp"
#include <limits>
#include <stdexcept>

namespace selenis {
namespace {
constexpr std::size_t maximum_numeric_bytes = 16 * 1024;
constexpr std::size_t maximum_log_bytes = 64 * 1024;
bool ascii_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}
}

std::int32_t lifecycle_int32_prefix(std::string_view value) {
    if (value.size() > maximum_numeric_bytes)
        throw std::length_error("debug numeric field exceeds project 16-KiB bound");
    std::size_t index = 0;
    while (index < value.size() && ascii_space(value[index])) ++index;
    bool negative = false;
    if (index < value.size() && (value[index] == '-' || value[index] == '+'))
        negative = value[index++] == '-';
    const auto positive_limit = static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max());
    const std::uint32_t limit = positive_limit + (negative ? 1u : 0u);
    std::uint32_t magnitude = 0;
    while (index < value.size() && value[index] >= '0' && value[index] <= '9') {
        const auto digit = static_cast<std::uint32_t>(value[index++] - '0');
        if (magnitude > (limit - digit) / 10u)
            throw std::out_of_range("debug numeric prefix exceeds supported int32 domain");
        magnitude = magnitude * 10u + digit;
    }
    if (negative && magnitude == positive_limit + 1u)
        return std::numeric_limits<std::int32_t>::min();
    const auto result = static_cast<std::int32_t>(magnitude);
    return negative ? -result : result;
}

DebugCommandState parse_debug_command_fields(
    const DebugCommandState& current,
    const std::map<std::string, std::string>& fields) {
    if (fields.find("server") != fields.end())
        throw std::invalid_argument("debug server requires an unimplemented real socket consumer");
    auto next = current;
    const auto mode = fields.find("mode");
    const auto level = fields.find("level");
    if (mode != fields.end()) next.mode = lifecycle_int32_prefix(mode->second);
    if (level != fields.end()) next.level = lifecycle_int32_prefix(level->second);
    return next;
}

bool debug_log_enabled(const DebugCommandState& state, std::int32_t message_level) noexcept {
    return state.mode != 0 && message_level <= state.level;
}

bool consume_debug_log(const DebugCommandState& state, std::int32_t message_level,
                       std::string_view message, const DebugLogSink& sink) {
    if (!sink) throw std::invalid_argument("debug logging requires a real sink");
    if (message.size() > maximum_log_bytes)
        throw std::length_error("debug message exceeds project 64-KiB bound");
    if (!debug_log_enabled(state, message_level)) return false;
    sink(message_level, message);
    return true;
}
}
