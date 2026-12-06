// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "font_layout.hpp"
#include <map>
#include <set>

namespace selenis {
struct ObservedTextCell {
    std::uint32_t id = 0;
    float advance = 0, local_x = 0;
};
struct ObservedTextBlock {
    std::vector<ObservedTextCell> cells;
    float width = 0, height = 0, main_y = 0, x = 0, y = 0;
    unsigned flags = 0;
    std::vector<ObservedTextCell> ruby_cells;
    float ruby_y = 0;
};
struct ObservedTextLine {
    std::vector<ObservedTextBlock> blocks;
    float width = 0, height = 0;
    std::uint32_t characters = 0;
    bool automatic = false;
    float ready_x = 0, ready_y = 0; // Actual saved Line transform, written by Ready.
    bool ready_origin_known = false; // Legacy archives lack this geometry fact.
    bool vertical = false; // Fix sets 90 degrees; later false does not reset it.
    float ready_anchor_x = 0, ready_anchor_y = 0;
};
struct ObservedTextPage {
    std::vector<ObservedTextLine> lines{1};
    float completed_height = 0;
    std::vector<float> indent_widths;
    std::vector<char32_t> indent_closers;
    std::map<char32_t, char32_t> indent_pairs;
    std::set<char32_t> wordparts, head, foot;
    int indent_range = 0;
    bool indent_nest = false, logical_range = false;
    bool skip_prohibit_once = false, moving_head = false, ready = false;
    ObservedTextPage();
};
struct ObservedWaitIconPlacement {
    std::size_t line_index = 0, block_index = 0;
    Point origin;
    bool inserted_empty_block = false;
};
ObservedWaitIconPlacement prepare_observed_wait_icon(ObservedTextPage& page,
    const FontStyle& style, const TextPageGeometry& geometry, float holder_width);
Point observed_wait_icon_origin(const ObservedTextPage& page, const FontStyle& style,
    const TextPageGeometry& geometry, const ObservedWaitIconPlacement& placement);
Affine2D observed_wait_icon_transform(const ObservedTextPage& page,
    const ObservedWaitIconPlacement& placement);
Affine2D observed_line_transform(const ObservedTextLine& line);
// The caller commits this complete value together with its actual glyph owner.
void configure_observed_text(ObservedTextPage& page, const ScriptTag& tag);
// Clear counts additional lines, characters and accepted failed-font prints.
// Wait-icon and indentation placeholders alone preserve first-line geometry.
bool observed_text_has_content(const ObservedTextPage& page);
void clear_observed_text(ObservedTextPage& page, const FontStyle& style, bool force = false);
bool linefeed_observed_text(ObservedTextPage& page, const FontStyle& style,
    const TextPageGeometry& geometry, bool omit_blank_line);
TextLogicalMetrics observed_text_metrics(const ObservedTextPage& page);
PreparedContinuousText prepare_observed_text(const TextLayoutRequest& request,
    const FontStyle& style, const TextPageGeometry& geometry,
    const ContinuousTextPage& page, const TextFontResolver& resolver,
    const TextFontBlockSelector& select_block = {});
// One indivisible block. Main and ruby have distinct real font selections and
// widths; the native line character count includes only the main characters.
PreparedContinuousText prepare_observed_ruby(const TextLayoutRequest& request,
    std::string_view ruby, const FontStyle& style, const TextPageGeometry& geometry,
    const ContinuousTextPage& page, const TextFontResolver& main_resolver,
    const TextFontResolver& ruby_resolver,
    const TextFontBlockSelector& select_main = {}, const TextFontBlockSelector& select_ruby = {});
FontStyle ruby_font_style(const FontStyle& style);
std::vector<TextGlyphPosition> ready_observed_text(ObservedTextPage& page,
    const FontStyle& style, const TextPageGeometry& geometry);
bool observed_font_layout(const FontStyle& style) noexcept;
} // namespace selenis
