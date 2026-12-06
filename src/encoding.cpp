// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/encoding.hpp"
#include <array>
#include <cerrno>
#include <algorithm>
#include <iconv.h>
#include <limits>
#include <stdexcept>

namespace selenis {
namespace {
const char* codec(std::string_view name) {
    if (name == "sjis") return "SHIFT_JIS";
    if (name == "euc") return "EUC-JP";
    if (name == "jis") return "ISO-2022-JP";
    if (name == "utf8") return "UTF-8";
    throw std::invalid_argument("encoding must be explicit sjis/euc/jis/utf8; no automatic detection");
}
class Descriptor {
public:
    Descriptor(const char* from, const char* to) : value_(iconv_open(to, from)) {
        if (value_ == reinterpret_cast<iconv_t>(-1))
            throw std::runtime_error("platform iconv cannot open the requested conversion");
    }
    ~Descriptor() { iconv_close(value_); }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    iconv_t get() const noexcept { return value_; }
private:
    iconv_t value_;
};
void append(std::string& result, const char* bytes, std::size_t amount, std::size_t limit) {
    if (amount > limit - result.size()) throw std::length_error("encoding output byte limit exceeded");
    result.append(bytes, amount);
}
void check_error(int error) {
    if (error == EINVAL) throw std::invalid_argument("incomplete encoded input");
    if (error == EILSEQ) throw std::invalid_argument("invalid or unrepresentable encoded input");
    throw std::runtime_error("platform iconv conversion failed");
}
void check_limits(std::string_view source, EncodingLimits limits) {
    if (!limits.max_source_bytes || !limits.max_output_bytes)
        throw std::invalid_argument("encoding limits must be positive");
    if (source.size() > limits.max_source_bytes)
        throw std::length_error("encoding source byte limit exceeded");
}
std::string convert_codecs(const char* from, const char* to, std::string_view source,
                           EncodingLimits limits) {
    check_limits(source, limits);
    if (std::string_view(from) == to) {
        if (source.size() > limits.max_output_bytes)
            throw std::length_error("encoding output byte limit exceeded");
        return std::string(source);
    }
    Descriptor descriptor(from, to);
    std::string result;
    char* input = const_cast<char*>(source.data());
    std::size_t remaining = source.size();
    std::array<char, 4096> buffer{};
    // Each call owns a descriptor; flushing prevents state from escaping JIS output.
    for (bool flush = false;;) {
        char* output = buffer.data();
        std::size_t available = buffer.size();
        const auto before = remaining;
        errno = 0;
        const auto status = flush
            ? iconv(descriptor.get(), nullptr, nullptr, &output, &available)
            : iconv(descriptor.get(), &input, &remaining, &output, &available);
        const int error = errno;
        const auto produced = buffer.size() - available;
        append(result, buffer.data(), produced, limits.max_output_bytes);
        if (status == static_cast<std::size_t>(-1)) {
            if (error == EILSEQ && std::string_view(to) == "CP932")
                throw Cp932InputError("invalid or unrepresentable encoded input");
            if (error != E2BIG) check_error(error);
            if (!produced && remaining == before)
                throw std::runtime_error("platform iconv made no progress");
            continue;
        }
        if (status) {
            if (std::string_view(to) == "CP932")
                throw Cp932InputError("non-reversible encoding substitution is unsupported");
            throw std::invalid_argument("non-reversible encoding substitution is unsupported");
        }
        if (flush) return result;
        if (remaining) throw std::runtime_error("platform iconv did not consume the input");
        flush = true;
    }
}
std::string_view prefix(std::string_view source) {
    return source.substr(0, source.find('\0'));
}
bool cp932_lead(unsigned char byte) {
    return (byte >= 0x81 && byte <= 0x9f) || (byte >= 0xe0 && byte <= 0xfc);
}
bool multi_lead(EngineCharset charset, unsigned char byte) {
    return charset == EngineCharset::cp932 ? cp932_lead(byte) : byte >= 0x80;
}
bool ini_space(unsigned char byte) {
    return byte == ' ' || byte == '\t' || byte == '\r' || byte == '\n';
}
std::int32_t classify_multibyte_index(EngineCharset charset, std::string_view source,
                                     std::size_t target, std::size_t& boundary) {
    // A monotonically advancing consumer can keep its last character boundary.
    // Both the indexed utility and ReplaceString use this one byte classifier.
    while (boundary < source.size() && source[boundary]) {
        const auto count = engine_character_size(charset, source, boundary);
        if (target >= boundary && target - boundary < count)
            return multi_lead(charset, static_cast<unsigned char>(source[boundary]))
                ? static_cast<std::int32_t>(target - boundary + 1) : 0;
        boundary += count;
    }
    return -1;
}
std::string fold_string(EngineCharset charset, std::string_view source,
                         bool upper, EncodingLimits limits) {
    check_limits(source, limits);
    engine_charset(static_cast<std::int32_t>(charset));
    source = prefix(source);
    std::string output;
    for (std::size_t position = 0; position < source.size();) {
        const auto count = engine_character_size(charset, source, position);
        const unsigned char byte = static_cast<unsigned char>(source[position]);
        if (count == 1 && (upper ? byte >= 'a' && byte <= 'z' : byte >= 'A' && byte <= 'Z')) {
            const char mapped = static_cast<char>(upper ? byte - 'a' + 'A' : byte - 'A' + 'a');
            append(output, &mapped, 1, limits.max_output_bytes);
        } else append(output, source.data() + position, count, limits.max_output_bytes);
        position += count;
    }
    return output;
}
}
std::string convert_encoding(std::string_view from, std::string_view to,
                             std::string_view source, EncodingLimits limits) {
    check_limits(source, limits);
    const auto from_codec = codec(from), to_codec = codec(to);
    return convert_codecs(from_codec, to_codec, source, limits);
}
EngineCharset engine_charset(std::int32_t value) {
    if (value == 0) return EngineCharset::cp932;
    if (value == 2) return EngineCharset::utf8;
    throw std::invalid_argument("engine charset supports explicit 0/2 only");
}
std::string engine_from_utf8(EngineCharset charset, std::string_view source, EncodingLimits limits) {
    engine_charset(static_cast<std::int32_t>(charset));
    return convert_codecs("UTF-8", charset == EngineCharset::cp932 ? "CP932" : "UTF-8", source, limits);
}
std::string engine_to_utf8(EngineCharset charset, std::string_view source, EncodingLimits limits) {
    engine_charset(static_cast<std::int32_t>(charset));
    return convert_codecs(charset == EngineCharset::cp932 ? "CP932" : "UTF-8", "UTF-8", source, limits);
}
std::size_t engine_character_size(EngineCharset charset, std::string_view source, std::size_t position) {
    engine_charset(static_cast<std::int32_t>(charset));
    if (position > source.size()) throw std::out_of_range("encoded byte cursor exceeds source extent");
    if (position == source.size() || source[position] == '\0') return 0;
    const auto byte = static_cast<unsigned char>(source[position]);
    std::size_t count = 1;
    if (charset == EngineCharset::cp932) count = cp932_lead(byte) ? 2 : 1;
    else if (byte >= 0x80) {
        count = 0;
        for (unsigned bit = 0x80; bit && (byte & bit); bit >>= 1) ++count;
    }
    if (count > source.size() - position
        || source.substr(position, count).find('\0') != std::string_view::npos)
        throw std::invalid_argument("incomplete charset byte span");
    return count;
}
EngineStringToken engine_read_string(EngineCharset charset, std::string_view source,
                                     char delimiter, EncodingLimits limits) {
    check_limits(source, limits);
    engine_charset(static_cast<std::int32_t>(charset));
    EngineStringToken result;
    while (result.next < source.size() && source[result.next] != '\0') {
        const auto byte = static_cast<unsigned char>(source[result.next]);
        const auto count = engine_character_size(charset, source, result.next);
        if (!multi_lead(charset, byte) && source[result.next] == delimiter) {
            result.delimiter_found = true;
            break;
        }
        result.next += count;
    }
    if (result.next > limits.max_output_bytes) throw std::length_error("encoded token output limit exceeded");
    if (result.next) result.value.assign(source.data(), result.next);
    return result;
}
std::string engine_lower_string(EngineCharset charset, std::string_view source, EncodingLimits limits) {
    return fold_string(charset, source, false, limits);
}
std::string engine_upper_string(EngineCharset charset, std::string_view source, EncodingLimits limits) {
    return fold_string(charset, source, true, limits);
}
std::string engine_trim_string(EngineCharset charset, std::string_view source, EncodingLimits limits) {
    check_limits(source, limits);
    engine_charset(static_cast<std::int32_t>(charset));
    source = prefix(source);
    std::size_t begin = 0, end = 0;
    bool content = false;
    for (std::size_t position = 0; position < source.size();) {
        const auto count = engine_character_size(charset, source, position);
        if (multi_lead(charset, static_cast<unsigned char>(source[position]))
            || !ini_space(static_cast<unsigned char>(source[position]))) {
            if (!content) { begin = position; content = true; }
            end = position + count;
        }
        position += count;
    }
    const auto size = content ? end - begin : 0;
    if (size > limits.max_output_bytes) throw std::length_error("trimmed output byte limit exceeded");
    return std::string(source.substr(begin, size));
}
std::int32_t engine_multibyte_index(EngineCharset charset, std::string_view source, std::int32_t index) {
    engine_charset(static_cast<std::int32_t>(charset));
    if (index < 0) return -1;
    std::size_t boundary = 0;
    return classify_multibyte_index(charset, source, static_cast<std::size_t>(index), boundary);
}
std::size_t engine_string_length(EngineCharset charset, std::string_view source, EncodingLimits limits) {
    check_limits(source, limits);
    engine_charset(static_cast<std::int32_t>(charset));
    std::size_t result = 0;
    for (std::size_t position = 0; position < source.size() && source[position]; ++result)
        position += engine_character_size(charset, source, position);
    return result;
}
std::string engine_substring(EngineCharset charset, std::string_view source,
                              std::int32_t position, std::int32_t count, EncodingLimits limits) {
    check_limits(source, limits);
    engine_charset(static_cast<std::int32_t>(charset));
    source = prefix(source);
    std::size_t begin = 0;
    while (position && begin < source.size()) {
        begin += engine_character_size(charset, source, begin);
        if (position > 0) --position;
    }
    auto end = begin;
    while (count && end < source.size()) {
        end += engine_character_size(charset, source, end);
        if (count > 0) --count;
    }
    if (end - begin > limits.max_output_bytes) throw std::length_error("substring output byte limit exceeded");
    return std::string(source.substr(begin, end - begin));
}
std::string engine_replace_string(EngineCharset charset, std::string_view source,
                                   std::string_view pattern, std::string_view replacement,
                                   EncodingLimits limits) {
    check_limits(source, limits);
    engine_charset(static_cast<std::int32_t>(charset));
    if (pattern.empty()) throw std::invalid_argument("empty replacement pattern is unsupported");
    if (source.size() > limits.max_output_bytes || pattern.size() > limits.max_source_bytes
        || replacement.size() > limits.max_source_bytes)
        throw std::length_error("literal replacement byte limit exceeded");
    std::string output(source);
    std::size_t search = 0, boundary = 0;
    while (search <= output.size()) {
        const auto match = output.find(pattern, search);
        if (match == output.npos) break;
        const auto classification = classify_multibyte_index(charset, output, match, boundary);
        if (classification > 1) { search = match + 1; continue; }
        if (replacement.size() > limits.max_output_bytes - (output.size() - pattern.size()))
            throw std::length_error("literal replacement output byte limit exceeded");
        const bool beyond_terminator = boundary < match && output[boundary] == '\0';
        output.replace(match, pattern.size(), replacement.data(), replacement.size());
        if (!beyond_terminator) boundary = match;
        search = match + replacement.size();
    }
    return output;
}
void engine_explode_append(EngineCharset charset, std::string_view source,
                            std::string_view delimiter, std::string_view skip_bytes,
                            std::vector<std::string>& output, EngineSplitLimits limits) {
    check_limits(source, limits.bytes);
    engine_charset(static_cast<std::int32_t>(charset));
    delimiter = prefix(delimiter);
    if (delimiter.empty() || !limits.max_parts) throw std::invalid_argument("split requires a delimiter and positive part limit");
    if (delimiter.size() > limits.bytes.max_source_bytes || skip_bytes.size() > limits.bytes.max_source_bytes)
        throw std::length_error("split configuration byte limit exceeded");
    std::size_t bytes = 0;
    for (const auto& value : output) {
        if (value.size() > limits.bytes.max_output_bytes - bytes) throw std::length_error("existing split output exceeds byte limit");
        bytes += value.size();
    }
    if (output.size() >= limits.max_parts) throw std::length_error("split part limit exceeded");
    auto staged = output;
    staged.emplace_back();
    source = prefix(source);
    const auto add = [&](std::string_view value) {
        if (value.size() > limits.bytes.max_output_bytes - bytes) throw std::length_error("split output byte limit exceeded");
        staged.back().append(value.data(), value.size()); bytes += value.size();
    };
    for (std::size_t position = 0; position < source.size();) {
        if (skip_bytes.find(source[position]) != skip_bytes.npos) {
            if (++position == source.size()) throw std::invalid_argument("split has a dangling skip byte");
            // Native LF re-enters delimiter processing; other quoted bytes
            // bypass it. Quoting is a byte operation, not a Unicode escape.
            if (source[position] == '\n') continue;
            add(source.substr(position, 1));
            ++position;
        } else if (source.substr(position, std::min(delimiter.size(), source.size() - position))
                   == delimiter.substr(0, std::min(delimiter.size(), source.size() - position))) {
            if (staged.size() == limits.max_parts) throw std::length_error("split part limit exceeded");
            // The actual CStringUtil caller also treats an equal delimiter
            // prefix at the C terminator as a split. Never read beyond it.
            staged.emplace_back(); position += std::min(delimiter.size(), source.size() - position);
        } else {
            const auto count = engine_character_size(charset, source, position);
            add(source.substr(position, count)); position += count;
        }
    }
    output.swap(staged);
}
void engine_explode_append(EngineCharset charset, std::string_view source,
                            std::string_view delimiter, std::vector<std::string>& output,
                            EngineSplitLimits limits) {
    engine_explode_append(charset, source, delimiter, {}, output, limits);
}
void engine_implode_append(const std::vector<std::string>& source,
                            std::string_view delimiter, std::string& output, EncodingLimits limits) {
    if (!limits.max_source_bytes || !limits.max_output_bytes) throw std::invalid_argument("join byte limits must be positive");
    std::size_t source_bytes = 0, size = output.size();
    if (size > limits.max_output_bytes || delimiter.size() > limits.max_source_bytes)
        throw std::length_error("join byte limit exceeded");
    for (std::size_t i = 0; i < source.size(); ++i) {
        if (source[i].size() > limits.max_source_bytes - source_bytes) throw std::length_error("join source byte limit exceeded");
        source_bytes += source[i].size();
        if (i) {
            if (delimiter.size() > limits.max_output_bytes - size) throw std::length_error("join output byte limit exceeded");
            size += delimiter.size();
        }
        if (source[i].size() > limits.max_output_bytes - size) throw std::length_error("join output byte limit exceeded");
        size += source[i].size();
    }
    if (source.empty()) return;
    std::string staged(output);
    staged.reserve(size);
    for (std::size_t i = 0; i < source.size(); ++i) {
        if (i) staged.append(delimiter.data(), delimiter.size());
        staged += source[i];
    }
    output.swap(staged);
}
}
