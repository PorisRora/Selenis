// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "encoding.hpp"
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {
struct IniLimits {
    std::size_t max_source_bytes = 8 * 1024 * 1024;
    std::size_t max_storage_bytes = 8 * 1024 * 1024;
    std::size_t max_output_bytes = 8 * 1024 * 1024;
    std::size_t max_sections = 256;
    std::size_t max_entries = 4096;
    std::size_t max_token_bytes = 16 * 1024;
    std::size_t max_header_records = 256;
};

// Owned full document, with no file/loader/runtime callback. Section/key lookup
// uses exact C-prefix bytes. Parsing replaces duplicate sections, keeps the last
// duplicate key, and preserves section spelling; it does not uppercase names.
class IniDocument final {
public:
    using Fields = std::map<std::string, std::string, std::less<>>;
    using Sections = std::map<std::string, Fields, std::less<>>;
    explicit IniDocument(EngineCharset charset = EngineCharset::utf8, IniLimits limits = {});
    EngineCharset charset() const noexcept { return charset_; }
    const IniLimits& limits() const noexcept { return limits_; }
    void set_charset(EngineCharset charset);
    // Bounded preparation then replacement; project admission failures retain
    // the old document rather than emulating native unchecked-memory effects.
    void parse(std::string_view source);
    std::optional<std::string> find_string(std::string_view section, std::string_view key) const;
    std::string get_string(std::string_view section, std::string_view key,
                            std::string_view fallback = {}) const;
    std::int32_t get_integer(std::string_view section, std::string_view key,
                              std::int32_t fallback = 0) const;
    bool get_boolean(std::string_view section, std::string_view key, bool fallback = false) const;
    std::vector<std::string> section_list() const;
    std::vector<std::string> key_list(std::string_view section) const;
    // Setter values are full length-bearing bytes, including NUL; no trimming,
    // deletion, automatic reparse or notification is implied by a setter.
    void set_string(std::string_view section, std::string_view key, std::string_view value);
    void set_integer(std::string_view section, std::string_view key, std::int32_t value);
    void set_boolean(std::string_view section, std::string_view key, bool value);
    std::string to_string() const;
    const Sections& sections() const noexcept { return sections_; }
private:
    EngineCharset charset_;
    IniLimits limits_;
    Sections sections_;
};
} // namespace selenis
