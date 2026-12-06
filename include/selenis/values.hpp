// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/capacity_defaults.hpp"
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <variant>

namespace selenis {
using ScriptValue = std::variant<std::int32_t, std::string>;
inline constexpr std::size_t maximum_pluto_variable_bytes =
    capacity::variable_bytes < 8 * 1024 * 1024
        ? capacity::variable_bytes : 8 * 1024 * 1024;
inline bool is_native_pluto_blob(std::string_view bytes) noexcept {
    constexpr std::string_view native_prefix("\x01\x00\x00\x00\x01\x00\x00\x00", 8);
    if (bytes.size() >= 12 && bytes.substr(0, 8) == native_prefix) {
        const auto type = static_cast<unsigned char>(bytes[8]);
        return bytes[9] == 0 && bytes[10] == 0 && bytes[11] == 0
            && (type == 1 || type == 3 || type == 4 || type == 5 || type == 101);
    }
    return false;
}
// Owned integer/string values; bounds are project policy, not native maxima.
void validate_script_value(const ScriptValue& value);
void validate_variable_name(std::string_view name);
std::string script_value_text(const ScriptValue& value);
}
