// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "encoding.hpp"
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {
inline constexpr std::string_view conditional_goto_name = "\vgoto";
inline constexpr std::string_view conditional_index_key = "\vindex";
std::string_view builtin_command_route(std::string_view name) noexcept;
// Exact command/key roles; independent of source, line and metadata flags.
bool conditional_command(std::string_view name) noexcept;
bool conditional_index_field(std::string_view command, std::string_view key) noexcept;
struct ScriptTag {
    std::string name;
    std::map<std::string, std::string> parameters;
    std::string source;
    std::int32_t line = -1;
    // Project provenance: the loader already ran (or diagnosed) this lua body.
    // Not an ASB field or a Lua-facing parameter.
    bool loader_lua_complete = false;
    // Owned DispatchEvent command, with native-observed empty source/line 0.
    // Allows an explicitly empty handler name without relaxing ordinary ingress.
    bool event_handler_command = false;
    // Explicit owning producer domain for command parameter String bytes.
    // Existing C++/ASB producers remain UTF-8. A native-profile producer must
    // set this from its selected parser, never from filename or byte guessing.
    // Not a parameter/key, source encoding detector or native ABI field.
    EngineCharset string_charset = EngineCharset::utf8;
};
// Optional host diagnostics, not an engine state checkpoint or command replay.
// Values are bounded copies of the expanded request that passed the tag filter.
struct CommandObservation {
    ScriptTag tag;
    std::uint64_t sequence = 0;
    std::size_t parameter_count = 0;
    bool truncated = false;
};
CommandObservation observe_command(const ScriptTag& tag, std::uint64_t sequence);
// Project input bounds; the complete native catalog and grammar remain unsupported.
std::size_t validate_tag(const ScriptTag& tag);

namespace detail {
// Shared by complete C++ tag admission and the incremental Lua table reader.
inline constexpr std::size_t maximum_tag_parameters = 128;
void validate_tag_header(const ScriptTag& tag);
struct TagPayloadSize {
    std::size_t bytes = 0;
    std::size_t pluto_extra = 0;
    void add(std::string_view command, std::string_view key, std::string_view value);
    void check_limit() const;
};
} // namespace detail
// Routing metadata remains visible to filters and handlers. Strict subset
// consumers can admit these otherwise-unused fields on generated commands.
bool event_routing_field(const ScriptTag& tag, std::string_view name) noexcept;
// Count only the original prefix; generated result bytes are not rescanned.
std::size_t dollar_passes(std::string_view value);
class CommandQueue {
public:
    static constexpr std::size_t maximum_pending = 1024;
    static constexpr std::size_t maximum_bytes = 4 * 1024 * 1024;
    static constexpr std::size_t maximum_dollar_passes = 32;
    void push(const ScriptTag& tag);
    ScriptTag pop();
    std::vector<ScriptTag> snapshot() const;
    void clear() noexcept;
    std::size_t size() const noexcept { return tags_.size(); }
    std::size_t byte_count() const noexcept { return bytes_; }
private:
    // Allows complete stack-query preflight without allocating queue copies.
    friend class ScriptScheduler;
    std::deque<ScriptTag> tags_;
    std::size_t bytes_ = 0;
};
}
