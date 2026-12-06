// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/values.hpp"
#include <tao/pegtl.hpp>
#include <algorithm>
#include <stdexcept>

namespace selenis {
namespace {
namespace peg = tao::pegtl;
// PEGTL decodes Unicode scalars; exclude C0, DEL and C1 controls.
struct string_scalar : peg::utf8::ranges<0x20, 0x7e, 0xa0, 0x10ffff> {};
struct string_value : peg::seq<peg::star<string_scalar>, peg::eof> {};
template<class Rule> struct value_action : peg::nothing<Rule> {};
template<> struct value_action<string_scalar> {
    template<class Input> static void apply(const Input& input, std::size_t& accepted_bytes) {
        accepted_bytes += input.size();
    }
};
std::string rejected_string_details(std::string_view text, std::size_t offset) {
    // Keep only a bounded byte window, never the original script payload. The
    // accepted-scalar action retains the prefix when the outer seq rewinds.
    constexpr std::size_t preceding_bytes = 8, window_bytes = 24;
    const auto begin = offset > preceding_bytes ? offset - preceding_bytes : 0;
    const auto end = begin + std::min(window_bytes, text.size() - begin);
    constexpr char hexadecimal[] = "0123456789abcdef";
    std::string hex;
    hex.reserve((end - begin) * 2);
    for (auto index = begin; index < end; ++index) {
        const auto byte = static_cast<unsigned char>(text[index]);
        hex += hexadecimal[byte >> 4];
        hex += hexadecimal[byte & 15];
    }
    return " [size=" + std::to_string(text.size()) + " offset=" + std::to_string(offset)
        + " window=" + std::to_string(begin) + " hex=" + hex + ']';
}
}
void validate_script_value(const ScriptValue& value) {
    if (const auto* text = std::get_if<std::string>(&value)) {
        if (text->size() > 16384) throw std::length_error("variable string exceeds 16 KiB");
        peg::memory_input<peg::tracking_mode::lazy> input(text->data(), text->size(), "variable string");
        std::size_t accepted_bytes = 0;
        if (!peg::parse<string_value, value_action>(input, accepted_bytes))
            throw std::invalid_argument("variable strings require valid UTF-8 without C0, DEL or C1 controls"
                + rejected_string_details(*text, accepted_bytes));
    }
}
void validate_variable_name(std::string_view name) {
    if (name.empty() || name.size() > 128)
        throw std::invalid_argument("variable name must contain from 1 to 128 bytes");
    const auto letter = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; };
    if (!letter(name.front())) throw std::invalid_argument("invalid first byte in variable name");
    for (const auto c : name)
        if (!letter(c) && !(c >= '0' && c <= '9') && c != '.')
            throw std::invalid_argument("unsupported byte in variable name");
}
std::string script_value_text(const ScriptValue& value) {
    if (const auto* number = std::get_if<std::int32_t>(&value)) return std::to_string(*number);
    return std::get<std::string>(value);
}
}
