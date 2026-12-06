// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/system_configuration.hpp"
#include "selenis/encoding.hpp"
#include <tao/pegtl.hpp>
#include <algorithm>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
std::string selected_section(const SystemConfigurationOptions& options) {
    if (!options.max_source_bytes || options.max_source_bytes > maximum_script_bytes
        || !options.max_decoded_bytes || options.max_decoded_bytes > maximum_script_bytes)
        throw std::invalid_argument("system.ini byte limits exceed the supported project bounds");
    if (options.source_encoding != SystemIniSourceEncoding::ascii
        && options.source_encoding != SystemIniSourceEncoding::utf8
        && options.source_encoding != SystemIniSourceEncoding::shift_jis
        && options.source_encoding != SystemIniSourceEncoding::cp932)
        throw std::invalid_argument("unsupported explicit system.ini source encoding");
    switch (options.profile) {
    case SystemConfigurationProfile::android_arm64_rev3294:
        if (!options.section.empty())
            throw std::invalid_argument("Android3294 system.ini profile requires its actual ANDROID section");
        return "ANDROID";
    case SystemConfigurationProfile::embedding_section:
        if (options.section.empty() || options.section.size() > 128)
            throw std::invalid_argument("embedding system.ini section requires a bounded explicit name");
        for (const unsigned char byte : options.section)
            if (byte < 32 || byte > 126)
                throw std::invalid_argument("embedding system.ini section requires an exact ASCII name");
        return options.section;
    default:
        throw std::invalid_argument("system.ini requires an explicitly selected configuration profile");
    }
}
void validate_utf8(std::string_view bytes) {
    namespace peg = tao::pegtl;
    using Utf8Text = peg::seq<peg::star<peg::utf8::any>, peg::eof>;
    peg::memory_input input(bytes.data(), bytes.size(), "system.ini UTF-8");
    if (!peg::parse<Utf8Text>(input))
        throw std::invalid_argument("system.ini contains invalid UTF-8");
}
std::string decoded_source(std::string_view bytes, const SystemConfigurationOptions& options) {
    // CSystemIni reads the complete physical member before CIni sees its first
    // NUL-terminated prefix. Do not turn a partial physical read into defaults.
    bytes = bytes.substr(0, bytes.find('\0'));
    if (bytes.substr(0, 3) == std::string_view("\xef\xbb\xbf", 3)
        || bytes.substr(0, 2) == std::string_view("\xff\xfe", 2)
        || bytes.substr(0, 2) == std::string_view("\xfe\xff", 2))
        throw std::invalid_argument("system.ini BOM formats are outside this explicit source contract");
    std::string result;
    switch (options.source_encoding) {
    case SystemIniSourceEncoding::ascii:
        for (const unsigned char byte : bytes)
            if (byte >= 128)
                throw std::invalid_argument("non-ASCII system.ini requires an explicit source encoding");
        if (bytes.size() > options.max_decoded_bytes)
            throw std::length_error("system.ini decoded byte limit exceeded");
        result.assign(bytes);
        break;
    case SystemIniSourceEncoding::utf8:
        if (bytes.size() > options.max_decoded_bytes)
            throw std::length_error("system.ini decoded byte limit exceeded");
        validate_utf8(bytes);
        result.assign(bytes);
        break;
    case SystemIniSourceEncoding::shift_jis:
        result = convert_encoding("sjis", "utf8", bytes,
            {options.max_source_bytes, options.max_decoded_bytes});
        validate_utf8(result);
        break;
    case SystemIniSourceEncoding::cp932:
        result = engine_to_utf8(EngineCharset::cp932, bytes,
            {options.max_source_bytes, options.max_decoded_bytes});
        validate_utf8(result);
        break;
    default:
        throw std::invalid_argument("unsupported explicit system.ini source encoding");
    }
    for (const unsigned char byte : result)
        if ((byte < 32 && byte != '\t' && byte != '\r' && byte != '\n') || byte == 127)
            throw std::invalid_argument("unsupported system.ini control byte");
    return result;
}
bool non_ascii(std::string_view text) {
    return std::any_of(text.begin(), text.end(), [](unsigned char byte) { return byte >= 128; });
}
}
SystemIniConfiguration read_system_ini_section(const IniDocument& document,
        std::string_view section, SystemIniConfiguration result) {
    result.width = document.get_integer(section, "WIDTH", result.width);
    result.height = document.get_integer(section, "HEIGHT", result.height);
    result.side_cut = document.get_boolean(section, "SIDECUT", result.side_cut);
    result.side_picture = document.get_string(section, "SIDE_PICTURE", result.side_picture);
    result.surface_cache_size = document.get_integer(section, "SURFACE_CACHE_SIZE", result.surface_cache_size);
    result.font_cache_size = document.get_integer(section, "FONT_CACHE_SIZE", result.font_cache_size);
    result.power_saving = document.get_integer(section, "POWER_SAVING", result.power_saving);
    result.boot = document.get_string(section, "BOOT", result.boot);
    result.charset = engine_upper_string(document.charset(), document.get_string(section, "CHARSET", result.charset),
        {document.limits().max_token_bytes, document.limits().max_token_bytes});
    result.script_charset = result.charset == "UTF-8" ? EngineCharset::utf8 : EngineCharset::cp932;
    result.no_save = document.get_boolean(section, "NO_SAVE", result.no_save);
    result.debug_mode = document.get_integer(section, "DEBUG_MODE", result.debug_mode);
    result.debug_level = document.get_integer(section, "DEBUG_LEVEL", result.debug_level);
    return result;
}
SystemConfigurationReadResult read_system_configuration(
        const Resources& readonly_sources, const SystemConfigurationOptions& options) {
    SystemConfigurationReadResult result;
    result.selected_section = selected_section(options);
    result.source_encoding = options.source_encoding;
    ResourceStreamLimits limits;
    limits.max_file_bytes = options.max_source_bytes;
    limits.max_buffer_bytes = options.max_source_bytes;
    auto stream = readonly_sources.open("system.ini", limits);
    if (!stream) return result;
    // Even a custom provider that ignores its requested limits is checked here.
    if (stream->size() > options.max_source_bytes)
        throw std::length_error("system.ini source byte limit exceeded");
    std::string bytes(static_cast<std::size_t>(stream->size()), '\0');
    for (std::size_t done = 0; done < bytes.size();) {
        const auto count = std::min(stream->max_read_bytes(), bytes.size() - done);
        if (stream->read_at(done, bytes.data() + done, count) != count)
            throw std::runtime_error("system.ini resource was truncated inside its declared extent");
        done += count;
    }
    auto decoded = decoded_source(bytes, options);
    IniLimits ini_limits;
    ini_limits.max_source_bytes = options.max_decoded_bytes;
    ini_limits.max_storage_bytes = options.max_decoded_bytes;
    ini_limits.max_output_bytes = options.max_decoded_bytes;
    ini_limits.max_sections = 257; // Up to 256 headers plus the native default section.
    result.document = IniDocument(EngineCharset::utf8, ini_limits);
    result.document.parse(decoded);
    result.configuration = read_system_ini_section(result.document, result.selected_section);
    if (non_ascii(result.configuration.boot) || non_ascii(result.configuration.side_picture)) {
        const bool matching = (options.source_encoding == SystemIniSourceEncoding::utf8
                               && result.configuration.script_charset == EngineCharset::utf8)
            || ((options.source_encoding == SystemIniSourceEncoding::shift_jis
                 || options.source_encoding == SystemIniSourceEncoding::cp932)
                && result.configuration.script_charset == EngineCharset::cp932);
        if (!matching)
            throw std::invalid_argument("non-ASCII system.ini resource names require matching explicit source encoding and CHARSET");
    }
    result.resource_present = true;
    return result;
}
}
