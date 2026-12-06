// SPDX-License-Identifier: GPL-3.0-or-later
#include "decimal_chars.hpp"
#include "selenis/command_policy.hpp"
#include "selenis/variable_commands.hpp"
#include "variant_numeric.hpp"
#include <tao/pegtl.hpp>
#include <array>
#include <charconv>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace selenis {
namespace {
static_assert(std::is_nothrow_move_assignable_v<VariableStore>,
              "variable text publication requires nonthrowing store move assignment");
constexpr std::size_t maximum_text_bytes = 16384;
using Parameters = std::map<std::string, std::string>;
const std::string* parameter(const Parameters& values, std::string_view key) {
    const auto found = values.find(std::string(key));
    return found == values.end() ? nullptr : &found->second;
}
void allowed(const ScriptTag& tag, std::initializer_list<std::string_view> keys) {
    for (const auto& item : tag.parameters) {
        bool found = false;
        for (const auto key : keys) if (item.first == key) { found = true; break; }
        if (!found && !event_routing_field(tag, item.first))
            { if (!command_log_and_return) throw std::invalid_argument("unsupported var parameter: " + item.first); }
    }
}
const std::string& required_name(const Parameters& values, std::string_view key) {
    const auto* name = parameter(values, key);
    if (!name) throw std::invalid_argument("var requires explicit " + std::string(key));
    validate_variable_name(*name);
    return *name;
}
void validate_ascii_text(const std::string& value) {
    validate_script_value(ScriptValue(value));
    for (const unsigned char byte : value)
        if (byte > 0x7e)
            throw std::invalid_argument("var system operands and selectors support printable ASCII only");
}
std::string_view text(const Parameters& values, std::string_view key) {
    const auto* value = parameter(values, key);
    if (!value) return {};
    validate_ascii_text(*value);
    return *value;
}
std::string_view required_text(const Parameters& values, std::string_view key) {
    if (!parameter(values, key))
        throw std::invalid_argument("var requires explicit " + std::string(key));
    return text(values, key);
}
std::string_view utf8_text(const Parameters& values, std::string_view key) {
    const auto* value = parameter(values, key);
    if (!value) return {};
    validate_script_value(ScriptValue(*value));
    return *value;
}
std::string_view encoded_text(const Parameters& values, std::string_view key, EngineCharset charset) {
    if (charset == EngineCharset::utf8) return utf8_text(values, key);
    const auto value = parameter(values, key);
    if (!value) return {};
    if (value->size() > maximum_text_bytes) throw std::length_error("var raw operand exceeds 16 KiB");
    return *value;
}
std::string_view length_source(const Parameters& values, EngineCharset charset) {
    if (charset != EngineCharset::utf8) return encoded_text(values, "source", charset);
    const auto* value = parameter(values, "source");
    if (!value) return {};
    if (value->size() > maximum_text_bytes) throw std::length_error("var length source exceeds 16 KiB");
    // GetLength counts non-NUL controls as text. Keep scalar validity and the
    // project's NUL boundary without widening stored values or other operands.
    namespace peg = tao::pegtl;
    using LengthText = peg::seq<peg::star<peg::utf8::range<1, 0x10ffff>>, peg::eof>;
    peg::memory_input<peg::tracking_mode::lazy> input(value->data(), value->size(), "var length source");
    if (!peg::parse<LengthText>(input))
        throw std::invalid_argument("var length source requires valid UTF-8 without NUL");
    return *value;
}
void set_text_result(VariableStore& store, std::string_view name, std::string output,
                      VariableTarget target, EngineCharset charset) {
    if (charset == EngineCharset::cp932) store.set_bytes(name, std::move(output), target);
    else store.set(name, std::move(output), target);
}
bool character_mode(const Parameters& values) {
    const auto* mode = parameter(values, "mode");
    return mode && *mode == "1";
}
std::string array_key(std::string_view prefix, std::string_view suffix) {
    std::string name(prefix);
    name += '.';
    name += suffix;
    validate_variable_name(name);
    return name;
}
VariableTarget destination(const Parameters& values) {
    const auto* local = parameter(values, "writelocal");
    if (!local) return VariableTarget::main;
    validate_ascii_text(*local);
    return *local == "0" ? VariableTarget::main : VariableTarget::current;
}
bool supported_mode(const Parameters& values) {
    const auto* mode = parameter(values, "mode");
    if (!mode) return true;
    validate_ascii_text(*mode);
    return *mode == "0" || *mode == "1";
}
std::int32_t index(const Parameters& values, std::string_view key) {
    auto source = text(values, key);
    if (source.empty()) return 0;
    if (source.front() == '+') {
        source.remove_prefix(1);
        if (source.empty() || source.front() == '-' || source.front() == '+')
            throw std::invalid_argument("var slice index must contain decimal digits");
    }
    std::int32_t result = 0;
    const auto parsed = std::from_chars(source.data(), source.data() + source.size(), result);
    if (parsed.ec == std::errc::result_out_of_range)
        throw std::out_of_range("var slice index exceeds int32 range");
    if (parsed.ec != std::errc{} || parsed.ptr != source.data() + source.size())
        throw std::invalid_argument("var slice index must be a complete decimal integer");
    return result;
}
// CommandVar's explicit date operand uses decimal atoi before conversion to
// uint32 seconds. Keep the defined signed-int domain and the numeric prefix.
std::uint32_t date_seconds(std::string_view bytes) {
    if (bytes.size() > maximum_text_bytes) throw std::length_error("var date unixtime exceeds 16 KiB");
    const auto first = bytes.find_first_not_of(" \t\n\r\f\v");
    if (first == bytes.npos) return 0;
    bytes.remove_prefix(first);
    if (bytes.front() == '+') {
        bytes.remove_prefix(1);
        if (bytes.empty() || bytes.front() < '0' || bytes.front() > '9') return 0;
    }
    std::int32_t value = 0;
    const auto parsed = parse_decimal_chars(bytes.data(), bytes.data() + bytes.size(), value);
    if (parsed.ec == std::errc::result_out_of_range)
        throw std::out_of_range("var date unixtime exceeds signed atoi range");
    return static_cast<std::uint32_t>(value);
}
std::int32_t integer_metric(float value) {
    // FCVTZS's finite signed32 domain is truncation toward zero. Reject other
    // inputs explicitly instead of invoking undefined C++ float conversion.
    const double promoted = value;
    if (!std::isfinite(promoted) || promoted < std::numeric_limits<std::int32_t>::min()
        || promoted > std::numeric_limits<std::int32_t>::max())
        throw std::invalid_argument("message metric lies outside finite signed32 domain");
    return static_cast<std::int32_t>(value);
}
}
void execute_variable_command(VariableStore& store, const ScriptTag& tag,
                              const ResourceExists& resource_exists,
                              const SoundInfoQuery& sound_info,
                              const PlatformStringQuery& platform_string,
                              std::optional<ScreenDimensions> screen_dimensions,
                              const FullscreenQuery& fullscreen,
                              const ExecutableParametersQuery& executable_parameters,
                              std::optional<bool> emote_backend_available,
                              const BacklogSizeQuery& backlog_size,
                              const DefaultSoundInfoQuery& default_sound_info,
                              const LayerInfoQuery& layer_info,
                              const BacklogTagsQuery& backlog_tags,
                              const MessageTagsQuery& message_tags,
                              const ResourceExists& save_resource_exists,
                              const MessageTextMetricsQuery& message_metrics,
                              const BacklogFontsQuery& backlog_fonts,
                              const MessageFontsQuery& message_fonts,
                              EngineCharset charset,
                              const FileTimestampQuery& file_timestamp,
                              const UnixTimeQuery& unix_time) {
    engine_charset(static_cast<std::int32_t>(charset));
    if (tag.name != "var") throw std::invalid_argument("expected native var tag");
    const auto& values = tag.parameters;
    const auto target = destination(values);
    if (const auto* data = parameter(values, "data")) {
        // Presence selects SetString before system dispatch, including empty data.
        allowed(tag, {"name", "data", "writelocal", "system"});
        const auto& name = required_name(values, "name");
        const std::size_t max_data_bytes = is_native_pluto_blob(*data)
            ? maximum_pluto_variable_bytes : maximum_text_bytes;
        if (data->size() > max_data_bytes)
            throw std::length_error("var data exceeds 16 KiB field budget");
        store.set_bytes(name, *data, target);
        return;
    }
    const auto* system = parameter(values, "system");
    if (!system) throw std::invalid_argument("var requires data or an explicit supported system");
    validate_ascii_text(*system);
    if (*system == "file_update_time") {
        allowed(tag, {"name", "system", "file", "format", "writelocal"});
        const auto& name = required_name(values, "name");
        // Rev3294's selected leaf owns a MAIN Variant assignment. It neither
        // routes through the current local bank nor uses the outer setter's
        // equality suppression/global-dirty notification.
        update_file_time_variable(store, name, encoded_text(values, "file", charset),
            encoded_text(values, "format", charset), charset, file_timestamp);
    } else if (*system == "delete") {
        // Rev3294's delete action does not read a carried id. Shared tag
        // validation/expansion still precede this consumer in Runtime.
        allowed(tag, {"name", "system", "writelocal", "id"});
        const auto* name = parameter(values, "name");
        store.erase(name ? std::string_view(*name) : std::string_view{}, target);
    } else if (*system == "get_exe_parameter") {
        execute_executable_parameters(store, tag, executable_parameters);
    } else if (*system == "is_emote") {
        allowed(tag, {"name", "system", "writelocal"});
        const auto& name = required_name(values, "name");
        if (!emote_backend_available)
            throw std::logic_error("var is_emote requires explicit backend availability");
        store.set(name, static_cast<std::int32_t>(*emote_backend_available), target);
    } else if (*system == "get_backlog_size") {
        allowed(tag, {"name", "system", "writelocal"});
        const auto& name = required_name(values, "name");
        if (!backlog_size) throw std::logic_error("var get_backlog_size requires an actual history owner");
        const auto size = backlog_size();
        if (size > INT32_MAX) throw std::length_error("backlog size exceeds Integer range");
        store.set(name, static_cast<std::int32_t>(size), target);
    } else if (*system == "get_backlog_tags" || *system == "get_message_tags") {
        const bool from_backlog = *system == "get_backlog_tags";
        if (from_backlog) allowed(tag, {"name", "system", "page", "allfont", "writelocal"});
        else allowed(tag, {"name", "system", "id", "allfont", "writelocal"});
        const auto& prefix = required_name(values, "name");
        (void)array_key(prefix, "size");
        std::optional<CapturedHistory> result;
        if (from_backlog) {
            const auto page = index(values, "page");
            if (!backlog_tags)
                throw std::logic_error("get_backlog_tags requires an actual captured history owner");
            if (page < 0) return;
            result = backlog_tags(static_cast<std::size_t>(page));
        } else {
            const auto id = text(values, "id");
            if (!message_tags)
                throw std::logic_error("get_message_tags requires an actual captured history owner");
            result = message_tags(id);
        }
        // Actual missing sources are no-write even when allfont is unsupported.
        if (!result) return;
        const auto* allfont = parameter(values, "allfont");
        std::optional<FontStack> fonts;
        if (allfont && *allfont != "0") {
            if (from_backlog) {
                if (!backlog_fonts) throw std::invalid_argument("allfont requires the captured page font baseline");
                fonts = backlog_fonts(static_cast<std::size_t>(index(values, "page")));
            } else {
                if (!message_fonts) throw std::invalid_argument("allfont requires the actual message font baseline");
                fonts = message_fonts(text(values, "id"));
            }
            if (!fonts) throw std::logic_error("present history has no captured font baseline");
        }
        publish_captured_history(store, prefix, *result, target, fonts ? &*fonts : nullptr, charset);
    } else if (*system == "get_message_layer_width" || *system == "get_message_layer_height"
               || *system == "get_message_layer_line_width" || *system == "get_message_layer_indent_nest") {
        allowed(tag, {"name", "system", "writelocal"});
        const auto& name = required_name(values, "name");
        if (!message_metrics)
            throw std::logic_error("message metrics require the actual selected logical page");
        const auto result = message_metrics();
        std::int32_t value;
        if (*system == "get_message_layer_indent_nest") {
            if (result.indent_depth > static_cast<std::uint32_t>(INT32_MAX))
                throw std::length_error("message indentation depth exceeds Integer range");
            value = static_cast<std::int32_t>(result.indent_depth);
        } else value = integer_metric(*system == "get_message_layer_width" ? result.width
            : *system == "get_message_layer_height" ? result.height : result.line_width);
        store.set(name, value, target);
    } else if (*system == "date") {
        allowed(tag, {"name", "system", "writelocal", "unixtime"});
        const auto& prefix = required_name(values, "name");
        const std::array<std::string,6> names{
            array_key(prefix,"year"), array_key(prefix,"month"), array_key(prefix,"day"),
            array_key(prefix,"hour"), array_key(prefix,"minute"), array_key(prefix,"second")};
        const auto* explicit_seconds = parameter(values, "unixtime");
        if (!explicit_seconds && !unix_time)
            throw std::logic_error("var date requires explicit unixtime or an owned wall-clock query");
        const auto seconds = explicit_seconds ? date_seconds(*explicit_seconds) : static_cast<std::uint32_t>(unix_time());
        const auto parts = file_timestamp_local(seconds);
        const std::array<std::int32_t,6> fields{parts.year, parts.month, parts.day, parts.hour, parts.minute, parts.second};
        auto staged = store;
        for (std::size_t i = 0; i < names.size(); ++i) staged.set(names[i], fields[i], target);
        store = std::move(staged);
    } else if (*system == "unixtime") {
        allowed(tag, {"name", "system", "writelocal"});
        const auto& name = required_name(values, "name");
        if (!unix_time) throw std::invalid_argument("unsupported var system: unixtime");
        const auto bits = static_cast<std::uint32_t>(unix_time());
        const auto signed_value = bits <= std::uint32_t(INT32_MAX)
            ? static_cast<std::int64_t>(bits) : static_cast<std::int64_t>(bits) - (std::int64_t{1} << 32);
        store.set(name, static_cast<std::int32_t>(signed_value), target);
    } else if (*system == "fullscreen") {
        allowed(tag, {"name", "system", "writelocal"});
        const auto& name = required_name(values, "name");
        if (!fullscreen)
            throw std::logic_error("unsupported var system fullscreen: an explicit window-state provider is required");
        const bool value = fullscreen();
        store.set(name, static_cast<std::int32_t>(value), target);
    } else if (*system == "screen_width" || *system == "screen_height") {
        allowed(tag, {"name", "system", "writelocal"});
        const auto& name = required_name(values, "name");
        if (!screen_dimensions)
            throw std::logic_error("var screen dimensions require explicit embedding metadata");
        if (screen_dimensions->width <= 0 || screen_dimensions->height <= 0)
            throw std::invalid_argument("var screen dimensions must be positive int32 values");
        store.set(name, *system == "screen_width" ? screen_dimensions->width
                                                  : screen_dimensions->height, target);
    } else if (*system == "os") {
        allowed(tag, {"name", "system", "writelocal"});
        const auto& name = required_name(values, "name");
        if (!platform_string) throw std::invalid_argument("var os requires an explicit platform string provider");
        auto platform = platform_string();
        validate_ascii_text(platform);
        store.set(name, ScriptValue(std::move(platform)), target);
    } else if (*system == "get_layer_info") {
        allowed(tag, {"name", "system", "id", "writelocal", "style"});
        const auto& prefix = required_name(values, "name");
        const auto id = required_text(values, "id");
        if (!layer_info) throw std::logic_error("get_layer_info requires an actual layer owner");
        const auto fields = layer_info(id);
        if (!fields) return;
        if (fields->size() > 64) throw std::length_error("layer information exceeds the bounded field subset");
        // Project atomic publication; the native property writes are sequential.
        auto staged = store;
        for (const auto& field : *fields) {
            if (field.first.empty()) throw std::invalid_argument("layer information field is empty");
            staged.set(array_key(prefix, field.first), field.second, target);
        }
        store = std::move(staged);
    } else if (*system == "get_sound_info") {
        allowed(tag, {"name", "system", "id", "writelocal"});
        const auto* id = parameter(values, "id");
        if (id) validate_ascii_text(*id);
        const auto& prefix = required_name(values, "name");
        const auto playing_name = array_key(prefix, "playing");
        const auto gain_name = array_key(prefix, "gain"), pan_name = array_key(prefix, "pan");
        if ((id && !sound_info) || (!id && !default_sound_info))
            throw std::logic_error("get_sound_info requires the selected real sound service");
        const auto result = id ? sound_info(*id) : std::optional<SoundInfo>(default_sound_info());
        // Project atomic publication; the native three writes are sequential.
        auto staged = store;
        staged.set(playing_name, result ? result->playing : std::int32_t(0), target);
        if (result) {
            staged.set(gain_name, result->gain, target);
            staged.set(pan_name, result->pan, target);
        }
        store = std::move(staged);
    } else if (*system == "file_exists" || *system == "file_exist") {
        allowed(tag, {"name", "system", "file", "save", "writelocal"});
        const auto& name = required_name(values, "name");
        // Native-profile filenames retain their selected engine bytes until
        // the Runtime resource boundary. The existing UTF8/public selector
        // contract remains ASCII; this does not relax keys or routing fields.
        const auto file = charset == EngineCharset::cp932
            ? encoded_text(values, "file", charset) : required_text(values, "file");
        if (file.empty() || file.size() > 1024)
            throw std::invalid_argument("var file existence requires a path of 1..1024 bytes");
        const auto* save = parameter(values, "save");
        if (save) validate_ascii_text(*save);
        const bool save_route = save && *save != "0";
        const auto& query = save_route ? save_resource_exists : resource_exists;
        if (!query) {
            if (save_route) throw std::invalid_argument("var file existence save route is unsupported without an explicit save query");
            throw std::logic_error("var file existence requires an explicit resource query");
        }
        const bool exists = query(file);
        store.set(name, static_cast<std::int32_t>(exists), target);
    } else if (*system == "var_exist") {
        allowed(tag, {"name", "system", "target", "local", "writelocal"});
        const auto& query = required_name(values, "target");
        const auto* local = parameter(values, "local");
        if (local) validate_ascii_text(*local);
        const bool exists = local && *local != "0" ? store.peek_current(query).has_value()
                                                  : store.peek(query).has_value();
        store.set(required_name(values, "name"), std::int32_t(exists), target);
    } else if (*system == "length") {
        allowed(tag, {"name", "system", "source", "mode", "writelocal"});
        if (!supported_mode(values)) return;
        const auto source = length_source(values, charset);
        const auto size = character_mode(values)
            ? engine_string_length(charset, source, {maximum_text_bytes, maximum_text_bytes}) : source.size();
        store.set(required_name(values, "name"), static_cast<std::int32_t>(size), target);
    } else if (*system == "find") {
        allowed(tag, {"name", "system", "source", "string", "writelocal"});
        const auto source = encoded_text(values, "source", charset), needle = encoded_text(values, "string", charset);
        const auto found = source.find(needle);
        const auto result = found == source.npos ? std::int32_t{-1} : static_cast<std::int32_t>(found);
        store.set(required_name(values, "name"), result, target);
    } else if (*system == "substr") {
        allowed(tag, {"name", "system", "source", "position", "length", "mode", "writelocal"});
        const auto position = index(values, "position"), count = index(values, "length");
        if (position < 0 || count < 0) throw std::invalid_argument("var slice indices must be nonnegative");
        const auto source = encoded_text(values, "source", charset);
        const auto start = static_cast<std::size_t>(position), size = static_cast<std::size_t>(count);
        if (start > source.size() || size > source.size() - start)
            throw std::invalid_argument("var slice exceeds source length");
        if (!supported_mode(values)) return;
        // The reference command checks the byte range before selecting mode.
        // Charset slicing then stops at the terminator, even if position/count
        // exceed the number of characters while remaining within that gate.
        const auto output = character_mode(values)
            ? engine_substring(charset, source, position, count, {maximum_text_bytes, maximum_text_bytes})
            : std::string(source.substr(start, size));
        // Byte slices that break a scalar remain outside the text-value domain;
        // the ordinary setter rejects them before changing the destination.
        set_text_result(store, required_name(values, "name"), output, target, charset);
    } else if (*system == "explode") {
        allowed(tag, {"name", "system", "source", "delimiter", "escape", "writelocal"});
        const auto& name = required_name(values, "name");
        if (!parameter(values, "source")) throw std::invalid_argument("var requires explicit source");
        const auto source = encoded_text(values, "source", charset);
        const auto delimiter = parameter(values, "delimiter") ? encoded_text(values, "delimiter", charset) : std::string_view(",");
        const auto escape = parameter(values, "escape") ? encoded_text(values, "escape", charset) : std::string_view("\\");
        std::vector<std::string> fields;
        engine_explode_append(charset, source, delimiter, escape, fields,
            {{maximum_text_bytes, maximum_text_bytes}, VariableStore::maximum_entries - 1});
        std::vector<std::pair<std::string, ScriptValue>> writes;
        writes.reserve(fields.size() + 1);
        writes.emplace_back(array_key(name, "size"), static_cast<std::int32_t>(fields.size()));
        for (std::size_t i = 0; i < fields.size(); ++i)
            writes.emplace_back(array_key(name, std::to_string(i)), std::move(fields[i]));
        // All map allocations and aggregate budget checks occur in an owned
        // copy. The live store, including managed caller locals, commits once.
        auto staged = store;
        for (auto& write : writes) {
            if (charset == EngineCharset::cp932 && std::holds_alternative<std::string>(write.second))
                staged.set_bytes(write.first, std::move(std::get<std::string>(write.second)), target);
            else staged.set(write.first, std::move(write.second), target);
        }
        store = std::move(staged);
    } else if (*system == "implode") {
        allowed(tag, {"name", "system", "source", "delimiter", "writelocal"});
        // The native presence gate precedes destination lookup and publication.
        if (!parameter(values, "source")) return;
        const auto& name = required_name(values, "name");
        const auto& source = required_name(values, "source");
        const auto delimiter = parameter(values, "delimiter") ? encoded_text(values, "delimiter", charset) : std::string_view(",");
        const bool current_only = target == VariableTarget::current && store.scope_depth() != 0;
        const auto read = [&](std::string_view key) {
            return current_only ? store.peek_current(key) : store.peek(key);
        };
        const auto size = read(array_key(source, "size"));
        std::int32_t count = 0;
        if (size) {
            const auto* integer = std::get_if<std::int32_t>(&*size);
            count = integer ? *integer : detail::variant_string_integer(std::get<std::string>(*size));
        }
        if (count > 4096) throw std::length_error("var implode size exceeds 4096");
        std::vector<std::string> fields;
        for (std::int32_t i = 0; i < count; ++i) {
            const auto value = read(array_key(source, std::to_string(i)));
            if (value) {
                auto component = script_value_text(*value);
                if (charset == EngineCharset::utf8) validate_script_value(ScriptValue(component));
                fields.push_back(std::move(component));
            } else fields.emplace_back();
        }
        std::string output;
        engine_implode_append(fields, delimiter, output, {maximum_text_bytes, maximum_text_bytes});
        auto staged = store;
        set_text_result(staged, name, std::move(output), target, charset);
        store = std::move(staged);
    } else throw std::invalid_argument("unsupported var system: " + *system);
}
}
