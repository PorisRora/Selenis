// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/commands.hpp"
#include "selenis/values.hpp"
#include <algorithm>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
bool identifier(std::string_view value) {
    for (const auto c : value) if (static_cast<unsigned char>(c) < 32 || c == 127) return false;
    return !value.empty() && value.size() <= 128;
}
std::size_t tag_bytes(const ScriptTag& tag) {
    std::size_t size = tag.name.size() + tag.source.size();
    for (const auto& field : tag.parameters) size += field.first.size() + field.second.size();
    return size;
}
}
// Rev3294 CArtemis::CArtemis 0x6ae068 binds these names to existing handlers.
std::string_view builtin_command_route(std::string_view name) noexcept {
    if (name == "animedel") return "lydel";
    if (name == "linkreset") return "linkenable";
    if (name == "sfadein") return "splay";
    if (name == "sfadeout") return "sstop";
    if (name == "sefadein") return "seplay";
    if (name == "sefadeout") return "sestop";
    return name;
}
bool conditional_command(std::string_view name) noexcept {
    return name == "if" || name == "elseif" || name == "loop" || name == conditional_goto_name;
}
CommandObservation observe_command(const ScriptTag& tag, std::uint64_t sequence) {
    CommandObservation result;
    result.sequence = sequence;
    result.parameter_count = tag.parameters.size();
    result.tag.name = tag.name;
    result.tag.source = tag.source;
    result.tag.line = tag.line;
    result.tag.string_charset = tag.string_charset;
    std::size_t remaining = 8192;
    for (const auto& field : tag.parameters) {
        if (result.tag.parameters.size() == 32 || field.first.size() >= remaining) {
            result.truncated = true;
            break;
        }
        remaining -= field.first.size();
        const auto length = std::min({field.second.size(), std::size_t(2048), remaining});
        result.tag.parameters.emplace(field.first, field.second.substr(0, length));
        result.truncated |= length != field.second.size();
        remaining -= length;
    }
    return result;
}
bool conditional_index_field(std::string_view command, std::string_view key) noexcept {
    return key == conditional_index_key && conditional_command(command);
}
std::size_t dollar_passes(std::string_view value) {
    const auto end = value.find_first_not_of('$');
    const auto count = end == value.npos ? value.size() : end;
    if (count > CommandQueue::maximum_dollar_passes)
        throw std::length_error("dollar expression pass count exceeds 32");
    return count;
}
bool event_routing_field(const ScriptTag& tag, std::string_view name) noexcept {
    return tag.event_handler_command && (name == "handler" || name == "file" || name == "label" || name == "call");
}
void detail::validate_tag_header(const ScriptTag& tag) {
    engine_charset(static_cast<std::int32_t>(tag.string_charset));
    if (tag.loader_lua_complete) {
        const auto body = tag.parameters.find("script");
        if (tag.name != "lua" || body == tag.parameters.end() || !body->second.empty())
            throw std::invalid_argument("processed lua metadata requires a lua block with an empty script field");
    }
    if (tag.event_handler_command && (!tag.source.empty() || tag.line != 0 || tag.loader_lua_complete))
        throw std::invalid_argument("event handler metadata requires empty source and line zero");
    if (!identifier(tag.name) && !conditional_command(tag.name)
        && !(tag.event_handler_command && tag.name.empty()))
        throw std::invalid_argument("tag name requires a bounded identifier or exact reserved conditional command");
    if (tag.source.size() > 1024 || tag.source.find('\0') != tag.source.npos || tag.line < -1)
        throw std::invalid_argument("invalid project tag source/line");
}
void detail::TagPayloadSize::add(std::string_view command, std::string_view key, std::string_view value) {
    constexpr std::size_t regular_field_bytes = 16 * 1024;
    const bool is_var_pluto_data = command == "var" && key == "data" && is_native_pluto_blob(value);
    const auto maximum_field_bytes = is_var_pluto_data ? maximum_pluto_variable_bytes : regular_field_bytes;
    if ((!identifier(key) && !conditional_index_field(command, key)) || value.size() > maximum_field_bytes)
        throw std::invalid_argument("tag parameter key/value exceeds project bounds");
    dollar_passes(value);
    bytes += key.size() + value.size();
    if (is_var_pluto_data && value.size() > regular_field_bytes)
        pluto_extra += value.size() - regular_field_bytes;
}
void detail::TagPayloadSize::check_limit() const {
    if (bytes > 64 * 1024 + pluto_extra) throw std::length_error("tag bytes exceed 64 KiB");
}
std::size_t validate_tag(const ScriptTag& tag) {
    detail::validate_tag_header(tag);
    if (tag.parameters.size() > detail::maximum_tag_parameters)
        throw std::length_error("tag parameter count exceeds 128");
    detail::TagPayloadSize size{tag.name.size() + tag.source.size()};
    for (const auto& field : tag.parameters)
        size.add(tag.name, field.first, field.second);
    size.check_limit();
    return size.bytes;
}
void CommandQueue::push(const ScriptTag& tag) {
    const auto size = validate_tag(tag);
    if (tags_.size() == maximum_pending || size > maximum_bytes - bytes_)
        throw std::length_error("command queue exceeds project count/byte budget");
    tags_.push_back(tag);
    bytes_ += size;
}
ScriptTag CommandQueue::pop() {
    if (tags_.empty()) throw std::logic_error("cannot pop empty command queue");
    const auto size = tag_bytes(tags_.front());
    ScriptTag result = std::move(tags_.front());
    tags_.pop_front(); bytes_ -= size;
    return result;
}
std::vector<ScriptTag> CommandQueue::snapshot() const {
    return {tags_.begin(), tags_.end()};
}
void CommandQueue::clear() noexcept { tags_.clear(); bytes_ = 0; }
}
