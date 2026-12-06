// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/conditional_commands.hpp"
#include <limits>
#include <stdexcept>

namespace selenis {
namespace {
bool space(unsigned char c) noexcept {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}
std::string_view field(const ScriptTag& tag, std::string_view name) {
    const auto found = tag.parameters.find(std::string(name));
    return found == tag.parameters.end() ? std::string_view{} : std::string_view(found->second);
}
}
std::int32_t conditional_atoi(std::string_view value) {
    if (value.size() > 16 * 1024) throw std::length_error("conditional text exceeds 16 KiB");
    std::size_t index = 0;
    while (index < value.size() && space(static_cast<unsigned char>(value[index]))) ++index;
    bool negative = false;
    if (index < value.size() && (value[index] == '+' || value[index] == '-'))
        negative = value[index++] == '-';
    const std::uint32_t maximum = negative ? 2147483648u : 2147483647u;
    std::uint32_t magnitude = 0;
    for (; index < value.size() && value[index] >= '0' && value[index] <= '9'; ++index) {
        const auto digit = static_cast<std::uint32_t>(value[index] - '0');
        if (magnitude > (maximum - digit) / 10)
            throw std::out_of_range("conditional decimal prefix exceeds int32");
        magnitude = magnitude * 10 + digit;
    }
    if (!negative) return static_cast<std::int32_t>(magnitude);
    if (magnitude == 2147483648u) return std::numeric_limits<std::int32_t>::min();
    return -static_cast<std::int32_t>(magnitude);
}
ConditionalRequest conditional_request(const ScriptTag& tag, std::size_t program_size) {
    if (!conditional_command(tag.name)) throw std::invalid_argument("not a conditional command");
    if (tag.name != conditional_goto_name && conditional_atoi(field(tag, "estimate")) != 0)
        return {};
    const auto index = conditional_atoi(field(tag, conditional_index_key));
    if (index < 0 || static_cast<std::size_t>(index) > program_size)
        throw std::out_of_range("conditional target must be within program blocks or EOF");
    return {static_cast<std::size_t>(index)};
}
}
