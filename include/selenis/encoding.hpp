// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {
class
#if defined(__ANDROID__)
    __attribute__((visibility("hidden")))
#endif
    Cp932InputError : public std::invalid_argument {
public:
    using std::invalid_argument::invalid_argument;
};

struct EncodingLimits {
    std::size_t max_source_bytes = 8 * 1024 * 1024;
    std::size_t max_output_bytes = 8 * 1024 * 1024;
};
// Explicit sjis/euc/jis/utf8 subset; platform iconv, not the native Babel engine.
std::string convert_encoding(std::string_view from, std::string_view to,
                             std::string_view source, EncodingLimits limits = {});

// Explicit owner state, distinct from the physical resource source encoding.
// Only the evidenced normal engine routes 0/2 are admitted. No process global.
enum class EngineCharset : std::int32_t { cp932 = 0, utf8 = 2 };
EngineCharset engine_charset(std::int32_t value);
std::string engine_from_utf8(EngineCharset charset, std::string_view source,
                             EncodingLimits limits = {});
std::string engine_to_utf8(EngineCharset charset, std::string_view source,
                           EncodingLimits limits = {});

// Native utilities inspect raw bytes, not Unicode scalar validity. The span is
// zero at the C terminator/end; incomplete spans reject instead of reading past
// the supplied extent. UTF-8's native lead-sized scan is separate from iconv.
std::size_t engine_character_size(EngineCharset charset, std::string_view source,
                                  std::size_t position);
struct EngineStringToken {
    std::string value;
    std::size_t next = 0; // Delimiter/NUL/end position, not consumed.
    bool delimiter_found = false;
};
EngineStringToken engine_read_string(EngineCharset charset, std::string_view source,
                                     char delimiter, EncodingLimits limits = {});
std::string engine_lower_string(EngineCharset charset, std::string_view source,
                                 EncodingLimits limits = {});
std::string engine_upper_string(EngineCharset charset, std::string_view source,
                                 EncodingLimits limits = {});
std::string engine_trim_string(EngineCharset charset, std::string_view source,
                                EncodingLimits limits = {});
// -1 outside the C prefix, 0 single byte, 1 lead, 2.. subsequent byte positions.
std::int32_t engine_multibyte_index(EngineCharset charset, std::string_view source,
                                    std::int32_t index);
std::size_t engine_string_length(EngineCharset charset, std::string_view source,
                                 EncodingLimits limits = {});
std::string engine_substring(EngineCharset charset, std::string_view source,
                              std::int32_t position, std::int32_t count,
                              EncodingLimits limits = {});
std::string engine_replace_string(EngineCharset charset, std::string_view source,
                                   std::string_view pattern, std::string_view replacement,
                                   EncodingLimits limits = {});
struct EngineSplitLimits {
    EncodingLimits bytes;
    std::size_t max_parts = 4096;
};
// Append to an existing owning vector/output. All byte/part checks precede
// publication; empty delimiter is explicitly outside this bounded contract.
void engine_explode_append(EngineCharset charset, std::string_view source,
                            std::string_view delimiter, std::string_view skip_bytes,
                            std::vector<std::string>& output, EngineSplitLimits limits = {});
void engine_explode_append(EngineCharset charset, std::string_view source,
                            std::string_view delimiter, std::vector<std::string>& output,
                            EngineSplitLimits limits = {});
void engine_implode_append(const std::vector<std::string>& source,
                            std::string_view delimiter, std::string& output,
                            EncodingLimits limits = {});
}
