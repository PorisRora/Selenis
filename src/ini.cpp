// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/ini.hpp"
#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
std::string_view prefix(std::string_view value) { return value.substr(0, value.find('\0')); }
bool space(unsigned char value) { return value == ' ' || value == '\t' || value == '\r' || value == '\n'; }
void charge(std::size_t& bytes, std::size_t amount, std::size_t limit) {
    if (amount > limit - bytes) throw std::length_error("INI owned byte limit exceeded");
    bytes += amount;
}
void validate_limits(const IniLimits& limits) {
    constexpr std::size_t hard_bytes = 512 * 1024 * 1024;
    if (!limits.max_source_bytes || limits.max_source_bytes > hard_bytes
        || !limits.max_storage_bytes || limits.max_storage_bytes > hard_bytes
        || !limits.max_output_bytes || limits.max_output_bytes > hard_bytes
        || !limits.max_sections || limits.max_sections > 65536
        || !limits.max_entries || limits.max_entries > 65536
        || !limits.max_token_bytes || limits.max_token_bytes > hard_bytes
        || !limits.max_header_records || limits.max_header_records > 65536)
        throw std::invalid_argument("INI limits exceed supported project bounds");
}
void validate_document(const IniDocument::Sections& sections, const IniLimits& limits) {
    if (sections.size() > limits.max_sections) throw std::length_error("INI section limit exceeded");
    std::size_t bytes = 0, entries = 0;
    for (const auto& section : sections) {
        if (section.first.size() > limits.max_token_bytes) throw std::length_error("INI section name limit exceeded");
        charge(bytes, section.first.size(), limits.max_storage_bytes);
        if (section.second.size() > limits.max_entries - entries) throw std::length_error("INI entry limit exceeded");
        entries += section.second.size();
        for (const auto& field : section.second) {
            if (field.first.size() > limits.max_token_bytes || field.second.size() > limits.max_token_bytes)
                throw std::length_error("INI token byte limit exceeded");
            charge(bytes, field.first.size(), limits.max_storage_bytes);
            charge(bytes, field.second.size(), limits.max_storage_bytes);
        }
    }
}
std::int32_t decimal_prefix(std::string_view source) {
    source = prefix(source);
    std::size_t position = 0;
    while (position < source.size() && (space(static_cast<unsigned char>(source[position]))
           || source[position] == '\v' || source[position] == '\f')) ++position;
    bool negative = false;
    if (position < source.size() && (source[position] == '+' || source[position] == '-'))
        negative = source[position++] == '-';
    const std::uint64_t limit = negative ? UINT64_C(2147483648) : UINT64_C(2147483647);
    std::uint64_t result = 0;
    while (position < source.size() && source[position] >= '0' && source[position] <= '9') {
        const auto digit = static_cast<unsigned>(source[position++] - '0');
        if (result > (limit - digit) / 10) throw std::out_of_range("INI decimal prefix exceeds signed32 range");
        result = result * 10 + digit;
    }
    return negative ? static_cast<std::int32_t>(-static_cast<std::int64_t>(result)) : static_cast<std::int32_t>(result);
}

// Independent record builder. It owns one pending section, then replaces that
// section's previous fields on flush. Parser control never reaches a provider.
class DocumentReader final {
public:
    DocumentReader(std::string_view source, EngineCharset charset, IniLimits limits)
        : source_(prefix(source)), charset_(charset), limits_(limits) {}
    IniDocument::Sections read() {
        IniDocument::Sections result;
        IniDocument::Fields fields;
        std::string section;
        std::size_t records = 0, headers = 0;
        const auto finish = [&] {
            result.insert_or_assign(section, std::move(fields));
            fields.clear();
            validate_document(result, limits_);
        };
        while (position_ < source_.size()) {
            while (position_ < source_.size() && space(static_cast<unsigned char>(source_[position_]))) ++position_;
            if (position_ == source_.size()) break;
            if (source_[position_] == ';') {
                while (position_ < source_.size() && source_[position_] != '\n')
                    position_ += engine_character_size(charset_, source_, position_);
                continue;
            }
            if (source_[position_] == '[') {
                if (++headers > limits_.max_header_records) throw std::length_error("INI header record limit exceeded");
                finish(); ++position_; section = section_name();
                continue;
            }
            if (++records > limits_.max_entries) throw std::length_error("INI field record limit exceeded");
            std::string key, value;
            // Native state0 copies the first ordinary character literally;
            // equals/backslash become structural only in the remaining key.
            append_character(key);
            bool equals = false;
            while (position_ < source_.size()) {
                if (source_[position_] == '=') { ++position_; equals = true; break; }
                if (source_[position_] == '\\') quoted_byte(key);
                else if (source_[position_] == '\r') ++position_;
                else append_character(key);
            }
            if (equals) {
                while (position_ < source_.size() && source_[position_] != '\n') {
                    if (source_[position_] == '\r') ++position_;
                    else append_character(value);
                }
                if (position_ < source_.size()) ++position_;
            }
            if (equals || !key.empty()) {
                const EncodingLimits bytes{limits_.max_token_bytes, limits_.max_token_bytes};
                fields.insert_or_assign(engine_trim_string(charset_, key, bytes), engine_trim_string(charset_, value, bytes));
            }
        }
        finish();
        return result;
    }
private:
    void append_bytes(std::string& token, std::string_view bytes) {
        if (bytes.size() > limits_.max_token_bytes - token.size()) throw std::length_error("INI token byte limit exceeded");
        token.append(bytes.data(), bytes.size());
    }
    void append_character(std::string& token) {
        const auto span = engine_character_size(charset_, source_, position_);
        append_bytes(token, source_.substr(position_, span)); position_ += span;
    }
    void quoted_byte(std::string& token) {
        if (++position_ == source_.size()) throw std::invalid_argument("INI section/key has a dangling escape");
        append_bytes(token, source_.substr(position_, 1)); ++position_;
    }
    std::string section_name() {
        std::string result;
        while (position_ < source_.size()) {
            if (source_[position_] == ']') { ++position_; return result; }
            if (source_[position_] == '\\') quoted_byte(result);
            else if (source_[position_] == '\r') ++position_;
            else append_character(result);
        }
        throw std::invalid_argument("INI section header is unterminated");
    }
    std::string_view source_;
    EngineCharset charset_;
    IniLimits limits_;
    std::size_t position_ = 0;
};
}
IniDocument::IniDocument(EngineCharset charset, IniLimits limits) : charset_(charset), limits_(limits) {
    engine_charset(static_cast<std::int32_t>(charset)); validate_limits(limits_);
}
void IniDocument::set_charset(EngineCharset charset) {
    engine_charset(static_cast<std::int32_t>(charset)); charset_ = charset;
}
void IniDocument::parse(std::string_view source) {
    if (source.size() > limits_.max_source_bytes) throw std::length_error("INI source byte limit exceeded");
    auto prepared = DocumentReader(source, charset_, limits_).read();
    sections_.swap(prepared);
}
std::optional<std::string> IniDocument::find_string(std::string_view section, std::string_view key) const {
    const auto owner = sections_.find(prefix(section));
    if (owner == sections_.end()) return {};
    const auto field = owner->second.find(prefix(key));
    return field == owner->second.end() ? std::nullopt : std::optional<std::string>(field->second);
}
std::string IniDocument::get_string(std::string_view section, std::string_view key, std::string_view fallback) const {
    if (const auto value = find_string(section, key)) return *value;
    if (fallback.size() > limits_.max_token_bytes) throw std::length_error("INI fallback string byte limit exceeded");
    return std::string(fallback);
}
std::int32_t IniDocument::get_integer(std::string_view section, std::string_view key, std::int32_t fallback) const {
    const auto value = find_string(section, key);
    return !value || value->empty() ? fallback : decimal_prefix(*value);
}
bool IniDocument::get_boolean(std::string_view section, std::string_view key, bool fallback) const {
    return get_integer(section, key, fallback ? 1 : 0) != 0;
}
std::vector<std::string> IniDocument::section_list() const {
    std::vector<std::string> result; result.reserve(sections_.size());
    for (const auto& section : sections_) result.push_back(section.first);
    return result;
}
std::vector<std::string> IniDocument::key_list(std::string_view section) const {
    std::vector<std::string> result;
    const auto found = sections_.find(prefix(section));
    if (found != sections_.end()) {
        result.reserve(found->second.size());
        for (const auto& field : found->second) result.push_back(field.first);
    }
    return result;
}
void IniDocument::set_string(std::string_view section, std::string_view key, std::string_view value) {
    section = prefix(section); key = prefix(key);
    if (section.size() > limits_.max_token_bytes || key.size() > limits_.max_token_bytes || value.size() > limits_.max_token_bytes)
        throw std::length_error("INI setter token byte limit exceeded");
    auto prepared = sections_;
    prepared[std::string(section)].insert_or_assign(std::string(key), std::string(value));
    validate_document(prepared, limits_);
    sections_.swap(prepared);
}
void IniDocument::set_integer(std::string_view section, std::string_view key, std::int32_t value) {
    set_string(section, key, std::to_string(value));
}
void IniDocument::set_boolean(std::string_view section, std::string_view key, bool value) {
    set_string(section, key, value ? "1" : "0");
}
std::string IniDocument::to_string() const {
    std::size_t bytes = 0;
    for (const auto& section : sections_) {
        if (!section.first.empty()) { charge(bytes, section.first.size(), limits_.max_output_bytes); charge(bytes, 4, limits_.max_output_bytes); }
        std::size_t width = 0;
        for (const auto& field : section.second) width = std::max(width, field.first.size());
        for (const auto& field : section.second) {
            charge(bytes, width, limits_.max_output_bytes); charge(bytes, 5, limits_.max_output_bytes);
            charge(bytes, field.second.size(), limits_.max_output_bytes);
        }
        charge(bytes, 2, limits_.max_output_bytes);
    }
    std::string result; result.reserve(bytes);
    for (const auto& section : sections_) {
        if (!section.first.empty()) { result += '['; result += section.first; result += "]\r\n"; }
        std::size_t width = 0;
        for (const auto& field : section.second) width = std::max(width, field.first.size());
        for (const auto& field : section.second) {
            result += field.first; result.append(width - field.first.size(), ' ');
            result += " = "; result += field.second; result += "\r\n";
        }
        result += "\r\n";
    }
    return result;
}
} // namespace selenis
