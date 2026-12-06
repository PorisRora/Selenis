// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include "encoding.hpp"
#include "ini.hpp"
#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {
struct IetWarning {
    std::int32_t line = 1;
    std::size_t byte_offset = 0;
    std::string code;
    std::string message;
};
struct IetDocument {
    std::string source;
    std::vector<ScriptTag> blocks;
    // Original starts of retained records; hidden goto shares its else/elseif '['.
    // BOM/CRLF and multibyte content are not removed from offset accounting.
    std::vector<std::size_t> record_offsets;
    std::map<std::string, std::size_t> labels;
    std::vector<IetWarning> warnings;
};

// Owned bounded UTF-8 subset; see docs/IET.md for grammar and exclusions.
// Optional initial BOM, LF/CRLF, horizontal tabs and consecutive tags supported.
// Records accept horizontal indentation/trailing space and tag-tail ;// comments.
// if/elseif/else//if lower to exact reserved conditional command/key roles.
// Other structural names remain literal. Malformed conditional nesting rejects.
// Raw [lua]...[/lua] becomes name="lua", parameters["script"] unchanged;
// loader_lua_complete remains false. Ordinary program registration must reject it.
// Input <=8 MiB, blocks+labels <=4096, retained string payload <=16 MiB.
// Source follows ordinary resource-key normalization, with ASCII required.
// Malformed/unsupported input throws invalid_argument; budgets throw length_error.
// Pure parsing: no Resources, Lua, expansion or command execution.
IetDocument decode_iet(std::string_view bytes, std::string_view source_key);

// Explicit native-profile frontend. Physical bytes are bounded first, then
// only their C prefix is scanned. Names/parameters retain that charset's raw
// bytes; conversion belongs at actual UTF8 consumers, not in this lexer.
struct IetParserOptions {
    EngineCharset charset = EngineCharset::utf8;
    // Borrowed only for this synchronous parse. Outputs own their strings.
    // Missing tag.ini is null; a real empty document remains a selected owner.
    const IniDocument* tag_configuration = nullptr;
    std::size_t max_work_bytes = 32 * 1024 * 1024;
    std::size_t max_warnings = 256;
    std::size_t max_warning_bytes = 16 * 1024;
};
IetDocument decode_iet(std::string_view bytes, std::string_view source_key,
                       const IetParserOptions& options);

// A reusable explicit charset/configuration owner. Each parse starts fresh
// preprocessing/cursor state; changing charset affects the next real scan.
// The selected tag.ini document is copied, so no provider or borrowed input
// survives the synchronous construction/configuration boundary.
class IetParser final {
public:
    explicit IetParser(IetParserOptions options = {});
    EngineCharset charset() const noexcept { return options_.charset; }
    void set_charset(EngineCharset charset);
    void set_tag_configuration(std::optional<IniDocument> document);
    IetDocument parse(std::string_view bytes, std::string_view source_key) const;
private:
    IetParserOptions options_;
    std::optional<IniDocument> tag_configuration_;
};
}
