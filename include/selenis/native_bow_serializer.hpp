// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "commands.hpp"
#include "font_state.hpp"
#include "read_tracking.hpp"
#include "variables.hpp"

#include <array>
#include <bitset>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace selenis {

struct BowSubframe {
    std::uint32_t rel_offset = 0;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> tags;
};

struct BowSaveSection {
    std::uint32_t tag = 0;
    std::string payload;
    std::vector<BowSubframe> subframes;
};

struct BowSaveArchive {
    std::string magic = "BOWS";
    std::uint32_t version = 1003;
    std::vector<BowSaveSection> sections;

    const BowSaveSection* find_section(std::uint32_t tag) const noexcept;
    BowSaveSection* find_section_mut(std::uint32_t tag) noexcept;
    void set_section(BowSaveSection section);
};

struct BowCaretSnapshot {
    std::int32_t field1 = 0;
    std::int32_t already_read = 0;
    std::string path;
    std::int32_t block_index = 0;
    std::optional<std::uint32_t> deadline;
    std::vector<ScriptTag> macro_blocks;
    std::int32_t macro_block_index = -1;
    ScriptTag block;
};

struct BowVariablesSnapshot {
    std::string cset = "'";
    std::vector<std::pair<std::string, std::string>> variables;
    std::vector<std::array<std::vector<std::pair<std::string, std::string>>, 3>> local_scopes;
};

struct BowGlyphSnapshot {
    bool enabled = false;
    bool rp_enabled = false;
    bool homing = false;
    std::string layer;
    std::string rp_layer;
    std::int32_t left = 0;
    std::int32_t top = 0;
    std::int32_t rp_left = 0;
    std::int32_t rp_top = 0;
};
struct BowTextTweenSnapshot {
    std::int32_t property = 6;
    bool entire = false;
    std::int32_t ease = 31;
    float delta = 0;
    std::uint32_t duration = 0;
    std::uint32_t delay = 0;
    bool random_delay = false;
    std::int32_t repeat = 0;
    bool to_offset = false;
};
// CIconInfo retains the last layer name even while disabled.
struct BowBacklogIcon {
    bool enabled = false;
    std::string layer;
};
using BowBacklogIcons = std::map<std::string, BowBacklogIcon, std::less<>>;
BowBacklogIcons decode_bow_backlog_icons(const BowSaveSection& section);
BowSaveSection encode_bow_backlog_icons(const BowBacklogIcons& icons);

using BowTextTweenMap = std::map<std::string, std::vector<BowTextTweenSnapshot>>;

// Tag-indexed storage preserves native scalar bit patterns and optional
// fields. Word 35 records the CFontProperty version independently of BOWS.
struct BowFontProperty {
    std::array<std::uint32_t, 41> words{};
    std::bitset<41> present;
    std::string face, ruby_face;
};
using BowFontTable = std::map<std::string, std::vector<BowFontProperty>, std::less<>>;
struct BowBacklogPage {
    std::array<float, 4> rectangle{};
    std::string annotation;
    std::vector<BowFontProperty> fonts;
    std::vector<ScriptTag> blocks;
};
struct BowBacklogData {
    std::vector<BowBacklogPage> pages;
    std::array<std::vector<BowTextTweenSnapshot>, 4> directional;
};

BowFontProperty native_bow_font(const FontStyle&);
std::optional<FontStyle> project_native_bow_font(const BowFontProperty&);
BowFontProperty decode_bow_font_defaults(const BowSaveSection&);
BowSaveSection encode_bow_font_defaults(const BowFontProperty&);
BowFontTable decode_bow_message_fonts(const BowSaveSection&);
BowSaveSection encode_bow_message_fonts(const BowFontTable&);
BowBacklogData decode_bow_backlog(const BowSaveSection&);
BowSaveSection encode_bow_backlog(const BowBacklogData&);

bool is_native_bow_magic(std::string_view bytes, std::string_view expected_magic = "BOWS") noexcept;

BowSaveArchive decode_bow_archive(
    std::string_view bytes,
    std::string_view expected_magic = "BOWS");

std::string encode_bow_archive(const BowSaveArchive& archive);

BowSaveArchive make_default_bows_archive();

void decode_bowg_global_data(
    std::string_view bytes,
    VariableStore& variables,
    ReadTracking& reads,
    ReadTracking::History* full_history_out = nullptr);

std::string encode_bowg_global_data(
    const VariableStore& variables,
    const ReadTracking& reads,
    const ReadTracking::History* baseline_history = nullptr);

void decode_bowx_system_data(
    std::string_view bytes,
    VariableStore& variables);

std::string encode_bowx_system_data(
    const VariableStore& variables);

std::uint8_t decode_bow_u8_section(const BowSaveSection& section);
BowSaveSection encode_bow_u8_section(std::uint32_t tag, std::uint8_t value);

std::int32_t decode_bow_i32_section(const BowSaveSection& section);
BowSaveSection encode_bow_i32_section(std::uint32_t tag, std::int32_t value);

std::string decode_bow_string_section(const BowSaveSection& section);
BowSaveSection encode_bow_string_section(std::uint32_t tag, std::string_view value);

std::vector<std::string> decode_bow_string_vec_section(const BowSaveSection& section);
BowSaveSection encode_bow_string_vec_section(
    std::uint32_t tag,
    const std::vector<std::string>& values);

BowTextTweenMap decode_bow_text_tween_map_section(const BowSaveSection& section);
BowSaveSection encode_bow_text_tween_map_section(std::uint32_t tag, const BowTextTweenMap& values);

ScriptTag decode_bow_block_section(const BowSaveSection& section);
BowSaveSection encode_bow_block_section(std::uint32_t tag, const ScriptTag& block);

BowCaretSnapshot decode_bow_caret_section(const BowSaveSection& section);
BowSaveSection encode_bow_caret_section(std::uint32_t tag, const BowCaretSnapshot& caret);

std::vector<BowCaretSnapshot> decode_bow_caret_vec_section(const BowSaveSection& section);
BowSaveSection encode_bow_caret_vec_section(
    std::uint32_t tag,
    const std::vector<BowCaretSnapshot>& carets);

std::map<std::string, std::vector<ScriptTag>> decode_bow_map_string_block_vec_section(
    const BowSaveSection& section);
BowSaveSection encode_bow_map_string_block_vec_section(
    std::uint32_t tag,
    const std::map<std::string, std::vector<ScriptTag>>& entries);

std::map<std::string, ScriptTag> decode_bow_map_string_block_section(
    const BowSaveSection& section);
BowSaveSection encode_bow_map_string_block_section(
    std::uint32_t tag,
    const std::map<std::string, ScriptTag>& entries);

std::map<std::int32_t, ScriptTag> decode_bow_map_i32_block_section(
    const BowSaveSection& section);
BowSaveSection encode_bow_map_i32_block_section(
    std::uint32_t tag,
    const std::map<std::int32_t, ScriptTag>& entries);

BowVariablesSnapshot decode_bow_variables_section(const BowSaveSection& section);
BowSaveSection encode_bow_variables_section(
    std::uint32_t tag,
    const BowVariablesSnapshot& snapshot);

std::map<std::int32_t, std::set<std::int32_t>> decode_bow_key_config_section(
    const BowSaveSection& section);
BowSaveSection encode_bow_key_config_section(
    std::uint32_t tag,
    const std::map<std::int32_t, std::set<std::int32_t>>& config);

std::map<std::string, BowGlyphSnapshot> decode_bow_glyph_map_section(
    const BowSaveSection& section);
BowSaveSection encode_bow_glyph_map_section(
    std::uint32_t tag,
    const std::map<std::string, BowGlyphSnapshot>& entries);

}  // namespace selenis
