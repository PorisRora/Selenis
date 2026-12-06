// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/resources.hpp"
#include "selenis/ini.hpp"

namespace selenis {
enum class SystemConfigurationProfile { not_selected, android_arm64_rev3294, embedding_section };
// The native detector's wider inference is not reconstructed. ASCII has the
// evidenced ordinary grammar. UTF-8, strict platform SHIFT_JIS and CP932
// decoding require an explicit physical source codec from the embedding.
enum class SystemIniSourceEncoding { ascii, utf8, shift_jis, cp932 };
struct SystemConfigurationOptions {
    SystemConfigurationProfile profile = SystemConfigurationProfile::not_selected;
    SystemIniSourceEncoding source_encoding = SystemIniSourceEncoding::ascii;
    // Only used by embedding_section. Exact ASCII name; no case/OS inference.
    std::string section;
    std::size_t max_source_bytes = maximum_script_bytes;
    std::size_t max_decoded_bytes = maximum_script_bytes;
};
// Typed ordinary CSystemIni/ReadSection values. Zero dimensions are actual
// native defaults, not a usable viewport; the host must supply/validate one.
// Strings are owned UTF-8 after the explicitly selected INI source conversion.
// charset selects the script/path default and is distinct from source_encoding.
struct SystemIniConfiguration {
    std::int32_t width = 0;
    std::int32_t height = 0;
    bool side_cut = false;
    std::string side_picture;
    std::int32_t surface_cache_size = 0;
    std::int32_t font_cache_size = 8 * 1024 * 1024;
    std::int32_t power_saving = 0;
    std::string boot = "main.iet";
    // ReadSection uppercases this C-prefix value. Exact UTF-8 selects engine2;
    // other values select engine0, independently of the physical source codec.
    std::string charset = "SHIFT_JIS";
    bool no_save = false;
    std::int32_t debug_mode = 0;
    std::int32_t debug_level = 0;
    EngineCharset script_charset = EngineCharset::cp932;
};
struct SystemConfigurationReadResult {
    SystemIniConfiguration configuration;
    bool resource_present = false;
    SystemIniSourceEncoding source_encoding = SystemIniSourceEncoding::ascii;
    std::string selected_section;
    // The whole read converts its explicitly selected source to owned UTF-8
    // before parsing. Unselected sections remain available to actual consumers.
    IniDocument document;
};
// Apply the twelve typed prior fallbacks without mutating the document or any
// runtime. Strings retain the supplied document's byte representation.
SystemIniConfiguration read_system_ini_section(const IniDocument& document,
    std::string_view section, SystemIniConfiguration prior = {});
// Read only the explicit Resources member system.ini; no cwd, script OS,
// arbitrary OS path, fallback file or mutation. Missing file uses pinned
// defaults. Section/key matching is exact; repeated section replaces its old
// fields and repeated key keeps the last value. An explicit empty string is
// retained, while empty numeric/boolean values keep their defaults.
// Unsupported profiles, encodings/BOMs, integer overflow and resource/parser
// budgets throw without publishing a partial result.
SystemConfigurationReadResult read_system_configuration(
    const Resources& readonly_sources, const SystemConfigurationOptions& options);
}
