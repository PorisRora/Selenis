// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/history_queries.hpp"
#include <algorithm>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace selenis {
namespace {
static_assert(std::is_nothrow_move_assignable_v<VariableStore>,
              "history result publication requires nonthrowing store move assignment");

void validate_token(std::string_view value) {
    if (value.size() > maximum_history_query_string_bytes)
        throw std::length_error("captured history component exceeds 16 KiB");
    if (value.empty())
        throw std::invalid_argument("captured history command/key is empty");
    for (const unsigned char byte : value) {
        if (byte < 0x20 || byte > 0x7e)
            throw std::invalid_argument("captured history command/key requires printable ASCII");
        if (byte == ',' || byte == '\\')
            throw std::invalid_argument("captured history command/key contains a delimiter");
    }
}
void append(std::string& output, std::string_view value) {
    if (value.size() > maximum_history_query_string_bytes - output.size())
        throw std::length_error("formatted captured history exceeds 16 KiB");
    output.append(value.data(), value.size());
}
std::string indexed_name(std::string_view prefix, std::string_view suffix) {
    std::string name(prefix);
    name += '.';
    name += suffix;
    validate_variable_name(name);
    return name;
}
}

std::string format_captured_history_tag(const ScriptTag& tag, EngineCharset charset) {
    validate_token(tag.name);
    engine_charset(static_cast<std::int32_t>(tag.string_charset));
    engine_charset(static_cast<std::int32_t>(charset));
    constexpr EncodingLimits limits{maximum_history_query_string_bytes, maximum_history_query_string_bytes};
    std::string output;
    append(output, tag.name);
    for (const auto& parameter : tag.parameters) {
        validate_token(parameter.first);
        const auto& value = parameter.second;
        if (value.size() > maximum_history_query_string_bytes)
            throw std::length_error("captured history component exceeds 16 KiB");
        const bool ascii = std::all_of(value.begin(), value.end(), [](unsigned char byte) {
            return byte >= 0x20 && byte <= 0x7e;
        });
        std::string encoded;
        std::string_view text = value;
        if (!ascii) {
            auto utf8 = tag.string_charset == EngineCharset::utf8 ? value
                : engine_to_utf8(tag.string_charset, value, limits);
            validate_script_value(ScriptValue(utf8));
            if (tag.string_charset != charset) {
                encoded = charset == EngineCharset::utf8 ? std::move(utf8) : engine_from_utf8(charset, utf8, limits);
                text = encoded;
            }
        }
        append(output, ",");
        append(output, parameter.first);
        append(output, ",");
        // The ASCII comma byte cannot occur inside a valid UTF-8 or CP932 character.
        while (true) {
            const auto comma = text.find(',');
            append(output, text.substr(0, comma));
            if (comma == text.npos) break;
            append(output, "\\,");
            text.remove_prefix(comma + 1);
        }
    }
    return output;
}

void publish_captured_history(VariableStore& store, std::string_view prefix,
                              const CapturedHistory& tags, VariableTarget target,
                              const FontStack* start_fonts, EngineCharset charset) {
    validate_variable_name(prefix);
    const auto size_name = indexed_name(prefix, "size");
    if (target != VariableTarget::main && target != VariableTarget::current)
        throw std::invalid_argument("unsupported history variable target");
    const auto fonts = start_fonts ? start_fonts->size() : 0;
    if (fonts > FontState::maximum_stack || fonts > maximum_history_query_tags
        || tags.size() > maximum_history_query_tags - fonts)
        throw std::length_error("captured history exceeds bounded result count");
    // Formatting, allocation and all bank budgets affect only this owned copy.
    auto staged = store;
    std::size_t index = 0;
    if (start_fonts) for (const auto& font : *start_fonts) {
        auto value = format_captured_history_tag(font_style_tag(font), charset);
        staged.set_bytes(indexed_name(prefix, std::to_string(index++)), std::move(value), target);
    }
    for (const auto& tag : tags) {
        auto value = format_captured_history_tag(tag, charset);
        staged.set_bytes(indexed_name(prefix, std::to_string(index++)), std::move(value), target);
    }
    staged.set(size_name, static_cast<std::int32_t>(index), target);
    store = std::move(staged);
}
}
