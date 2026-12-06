// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/observed_font_layout.hpp"
#include <algorithm>
#include <bitset>
#include <cfenv>
#include <cmath>
#include <iterator>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
constexpr std::size_t maximum_items = 2048, maximum_lines = 1024;
constexpr float maximum_metric = 1000000;
constexpr unsigned head_flag = 1, foot_flag = 2, opener_flag = 4, closer_flag = 8;
// Project content role, distinct from the native classification bits and the
// zero-character indentation placeholder. Width alone cannot distinguish them.
constexpr unsigned missing_block_flag = 16;
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559
    && std::numeric_limits<float>::radix == 2 && std::numeric_limits<float>::digits == 24
    && std::numeric_limits<float>::min_exponent == -125 && std::numeric_limits<float>::max_exponent == 128,
    "observed text requires IEEE binary32");

void rounding_valid() {
    if (std::fegetround() != FE_TONEAREST)
        throw std::invalid_argument("observed text metrics require FE_TONEAREST");
}

float add(float a, float b) { volatile float value = a + b; return value; }
float subtract(float a, float b) { volatile float value = a - b; return value; }
float multiply(float a, float b) { volatile float value = a * b; return value; }
float divide(float a, float b) { volatile float value = a / b; return value; }
float metric(double value, bool nonnegative = false) {
    if (!std::isfinite(value) || std::abs(value) > maximum_metric || (nonnegative && value < 0))
        throw std::invalid_argument("observed text metric outside finite project bounds");
    return static_cast<float>(value);
}
void count_bound(std::size_t value, std::size_t maximum = maximum_items) {
    if (value > maximum) throw std::length_error("observed text metadata count budget exceeded");
}
struct Scalar { char32_t code; std::size_t begin, end; };
std::vector<Scalar> decode(std::string_view text, std::size_t bytes, std::size_t count, bool print) {
    count_bound(text.size(), bytes);
    std::vector<Scalar> result;
    for (std::size_t at = 0; at < text.size();) {
        const auto begin = at;
        const auto first = static_cast<unsigned char>(text[at++]);
        char32_t code = first, minimum = 0;
        unsigned following = 0;
        if (first >= 0xc2 && first <= 0xdf) { code = first & 31; following = 1; minimum = 0x80; }
        else if (first >= 0xe0 && first <= 0xef) { code = first & 15; following = 2; minimum = 0x800; }
        else if (first >= 0xf0 && first <= 0xf4) { code = first & 7; following = 3; minimum = 0x10000; }
        else if (first >= 0x80) throw std::invalid_argument("observed text invalid UTF-8 leader");
        if (following > text.size() - at) throw std::invalid_argument("observed text truncated UTF-8");
        for (unsigned i = 0; i < following; ++i) {
            const auto next = static_cast<unsigned char>(text[at++]);
            if ((next & 0xc0) != 0x80) throw std::invalid_argument("observed text invalid UTF-8 continuation");
            code = (code << 6) | (next & 63);
        }
        if (!code || code < minimum || code > 0x10ffff || (code >= 0xd800 && code <= 0xdfff))
            throw std::invalid_argument("observed text invalid Unicode scalar or NUL");
        if (print && code == U'\r') {
            if (at == text.size() || text[at] != '\n')
                throw std::invalid_argument("observed text bare CR unsupported");
            ++at; code = U'\n';
        }
        if (print && ((code < 32 && code != U'\n') || (code >= 0x7f && code <= 0x9f)
            || code == 0x200c || code == 0x200d || (code >= 0xfe00 && code <= 0xfe0f)
            || (code >= 0xe0100 && code <= 0xe01ef)))
            throw std::invalid_argument("observed text control/shaping sequence unsupported");
        count_bound(result.size() + 1, count);
        result.push_back({code, begin, at});
    }
    return result;
}
std::set<char32_t> character_set(std::string_view text) {
    std::set<char32_t> result;
    for (const auto& value : decode(text, 16 * 1024, maximum_items, false)) result.insert(value.code);
    return result;
}
std::size_t word_run_end(const std::vector<Scalar>& input, std::size_t at,
                         const std::set<char32_t>& parts) {
    const auto member = [&parts](char32_t code) {
        if (code == U'\n') return false;
        if (!parts.empty()) return parts.count(code) != 0;
        return (code >= U'A' && code <= U'Z') || (code >= U'a' && code <= U'z');
    };
    auto end = at + 1;
    if (member(input[at].code))
        while (end < input.size() && member(input[end].code)) ++end;
    return end;
}
std::set<char32_t> default_head() {
    constexpr char32_t text[] = U"!?%)]},.:;\u3001\u3002\uff0c\uff0e\u30fb\uff1a\uff1b\uff01\uff1f\u300d\u300f\uff09\uff5d\u3015\uff3d\u3011";
    return {std::begin(text), std::end(text) - 1};
}
std::set<char32_t> default_foot() {
    constexpr char32_t text[] = U"([{\u300c\u300e\uff08\uff5b\u3014\uff3b\u3010";
    return {std::begin(text), std::end(text) - 1};
}
std::string_view parameter(const ScriptTag& tag, const char* key) {
    const auto found = tag.parameters.find(key);
    return found == tag.parameters.end() ? std::string_view{} : found->second;
}
bool boolean_parameter(const ScriptTag& tag, const char* key) {
    const auto found = tag.parameters.find(key);
    return found != tag.parameters.end() && found->second != "0";
}
int bounded_atoi(std::string_view text) {
    std::size_t at = 0;
    while (at < text.size() && (text[at] == ' ' || (text[at] >= '\t' && text[at] <= '\r'))) ++at;
    bool negative = false;
    if (at < text.size() && (text[at] == '+' || text[at] == '-')) negative = text[at++] == '-';
    unsigned value = 0;
    const auto limit = negative ? unsigned(std::numeric_limits<int>::max()) + 1 : unsigned(std::numeric_limits<int>::max());
    while (at < text.size() && text[at] >= '0' && text[at] <= '9') {
        const auto digit = unsigned(text[at++] - '0');
        if (value > (limit - digit) / 10) throw std::invalid_argument("observed text atoi overflow unsupported");
        value = value * 10 + digit;
    }
    if (negative && value == unsigned(std::numeric_limits<int>::max()) + 1) return std::numeric_limits<int>::min();
    return negative ? -static_cast<int>(value) : static_cast<int>(value);
}
std::size_t validate_page(const ObservedTextPage& page, std::size_t* block_count = nullptr) {
    if (page.lines.empty()) throw std::invalid_argument("observed text requires a current line");
    count_bound(page.lines.size(), maximum_lines);
    count_bound(page.indent_widths.size()); count_bound(page.indent_closers.size());
    count_bound(page.indent_pairs.size()); count_bound(page.wordparts.size());
    count_bound(page.head.size()); count_bound(page.foot.size());
    if (page.indent_widths.size() != page.indent_closers.size())
        throw std::logic_error("observed text indent stacks disagree");
    metric(page.completed_height, true);
    for (auto width : page.indent_widths) metric(width, true);
    std::size_t blocks = 0, cells = 0;
    std::bitset<maximum_items> ids;
    std::uint32_t largest_id = 0;
    for (const auto& line : page.lines) {
        metric(line.width, true); metric(line.height, true);
        if (line.ready_origin_known) {
            metric(line.ready_x); metric(line.ready_y); metric(line.ready_anchor_x); metric(line.ready_anchor_y);
        }
        std::size_t characters = 0;
        for (const auto& block : line.blocks) {
            count_bound(++blocks);
            metric(block.width, true); metric(block.height, true);
            metric(block.main_y); metric(block.ruby_y); metric(block.x); metric(block.y);
            if (block.flags & ~(15u | missing_block_flag)) throw std::invalid_argument("observed text unknown block flags");
            if ((block.flags & missing_block_flag) && (!block.cells.empty() || block.width != 0))
                throw std::invalid_argument("observed missing-font block requires no cells and zero width");
            for (const auto* group : {&block.cells, &block.ruby_cells})
                for (const auto& cell : *group) {
                    count_bound(++cells); metric(cell.advance); metric(cell.local_x);
                    if (cell.id >= maximum_items || ids[cell.id])
                        throw std::logic_error("observed text duplicate/out-of-budget logical ID");
                    ids.set(cell.id);
                    largest_id = std::max(largest_id, cell.id);
                }
            characters += block.cells.size();
        }
        if (characters != line.characters) throw std::logic_error("observed text line character count disagrees");
    }
    if (cells && largest_id != cells - 1) throw std::logic_error("observed text logical IDs are not dense");
    if (block_count) *block_count = blocks;
    return cells;
}
struct Attributes {
    float width, height, left, top, main_y, block_height;
    std::string_view align;
    bool hung, vertical;
};
Attributes attributes(const FontStyle& style, const TextPageGeometry& geometry) {
    rounding_valid();
    if (!style.size || style.size > 512 || style.shadow > 64 || style.outline > 64
        || style.ruby_shadow > 64 || style.ruby_outline > 64
        || style.layout.ruby_size.value_or(0) > 512)
        throw std::invalid_argument("observed text font size/decoration outside project bounds");
    if (!std::isfinite(style.alpha) || style.alpha < 0 || style.alpha > 1
        || !std::isfinite(style.rotate) || std::abs(style.rotate) > maximum_metric
        || !std::isfinite(style.xscale) || std::abs(style.xscale) > 10000
        || !std::isfinite(style.yscale) || std::abs(style.yscale) > 10000)
        throw std::invalid_argument("observed font birth properties exceed ordinary bounds");
    metric(geometry.width, true); metric(geometry.height, true); metric(geometry.line_spacing, true);
    metric(geometry.origin.x); metric(geometry.origin.y);
    const auto& p = style.layout;
    const auto width = metric(p.width ? double(*p.width) : geometry.width, true);
    const auto height = metric(p.height ? double(*p.height) : geometry.height, true);
    if (width <= 0 || height <= 0) throw std::invalid_argument("observed text requires positive dimensions");
    const auto top = metric(p.space_top.value_or(0)), middle = metric(p.space_middle.value_or(0));
    const auto bottom = metric(p.space_bottom.value_or(0));
    const auto ruby = add(add(add(top, float(p.ruby_size.value_or(0))), float(style.ruby_shadow)),
                          multiply(2, float(style.ruby_outline)));
    const auto main_y = metric(add(middle, ruby));
    const auto block_height = metric(add(bottom, add(add(add(main_y, float(style.size)),
                                  float(style.shadow)), multiply(2, float(style.outline)))), true);
    const std::string_view align = p.align ? std::string_view(*p.align) : std::string_view("left");
    if (align != "left" && align != "center" && align != "right" && align != "equalize")
        throw std::invalid_argument("observed text alignment unsupported");
    return {width, height, metric(p.left ? double(*p.left) : geometry.origin.x),
            metric(p.top ? double(*p.top) : geometry.origin.y), main_y, block_height, align, style.hung, style.vertical};
}
void fix(ObservedTextLine& line, const Attributes& a) {
    if (line.height == 0) line.height = a.block_height;
    float x = 0, gap = 0;
    if (a.align == "center") x = multiply(subtract(a.width, line.width), 0.5f);
    else if (a.align == "right") x = subtract(a.width, line.width);
    else if (a.align == "equalize" && line.blocks.size() >= 2)
        gap = divide(subtract(a.width, line.width), float(line.blocks.size() - 1));
    for (auto& block : line.blocks) {
        block.x = metric(x); block.y = metric(subtract(line.height, block.height));
        x = add(x, add(gap, block.width));
    }
    if (a.vertical) line.vertical = true;
}
void push_line(ObservedTextLine& line, ObservedTextBlock block) {
    line.width = metric(add(line.width, block.width), true);
    line.height = std::max(line.height, block.height);
    line.characters += static_cast<std::uint32_t>(block.cells.size());
    line.blocks.push_back(std::move(block));
}
ObservedTextBlock pop_line(ObservedTextLine& line) {
    auto block = std::move(line.blocks.back()); line.blocks.pop_back();
    line.width = metric(subtract(line.width, block.width), true);
    line.characters -= static_cast<std::uint32_t>(block.cells.size());
    line.height = 0;
    for (const auto& remaining : line.blocks) line.height = std::max(line.height, remaining.height);
    return block;
}
void pop_indent(ObservedTextPage& page) {
    page.indent_widths.pop_back(); page.indent_closers.pop_back();
}
ObservedTextBlock indent_block(float width, const Attributes& a) {
    ObservedTextBlock block;
    block.width = width; block.height = a.block_height; block.main_y = a.main_y;
    return block;
}
bool empty_line(const ObservedTextLine& line) {
    return line.blocks.empty() || (line.blocks.size() == 1 && line.blocks.front().cells.empty());
}
void new_line(ObservedTextPage& page, const Attributes& a, bool automatic, float incoming_width = 0) {
    count_bound(page.lines.size() + 1, maximum_lines);
    fix(page.lines.back(), a);
    page.completed_height = metric(add(page.completed_height, page.lines.back().height), true);
    page.lines.emplace_back(); page.lines.back().automatic = automatic; page.ready = false;
    if (!page.indent_widths.empty()) {
        if (automatic && add(page.indent_widths.back(), incoming_width) > a.width) pop_indent(page);
        else push_line(page.lines.back(), indent_block(page.indent_widths.back(), a));
    }
    if (!automatic) page.skip_prohibit_once = true;
}
bool push_block(ObservedTextPage& page, ObservedTextBlock block, const Attributes& a,
                std::size_t& operations, std::size_t depth = 0) {
    if (++operations > 16384 || depth > maximum_items)
        throw std::length_error("observed text reflow operation budget exceeded");
    page.ready = false;
    auto& current = page.lines.back();
    if (add(current.width, block.width) > a.width) {
        if (current.width <= a.width && (block.flags & head_flag) && a.hung && !page.moving_head) {
            push_line(current, std::move(block)); return true;
        }
        std::vector<ObservedTextBlock> foot;
        while (current.blocks.size() >= 2 && (current.blocks.back().flags & foot_flag))
            foot.push_back(pop_line(current));
        new_line(page, a, true, block.width);
        for (auto it = foot.rbegin(); it != foot.rend(); ++it)
            if (!push_block(page, std::move(*it), a, operations, depth + 1)) return false;
        return push_block(page, std::move(block), a, operations, depth + 1);
    }
    // Capacity uses its historical accumulator, not the current maximum line height.
    if (add(page.completed_height, block.height) > a.height) return false;
    if (page.lines.size() >= 2 && (block.flags & head_flag) && empty_line(current)
        && page.lines[page.lines.size() - 2].blocks.size() >= 2) {
        const auto previous_index = page.lines.size() - 2;
        auto previous = pop_line(page.lines[previous_index]);
        page.moving_head = true;
        if (!push_block(page, std::move(previous), a, operations, depth + 1)) return false;
        fix(page.lines[previous_index], a);
        return push_block(page, std::move(block), a, operations, depth + 1);
    }
    push_line(current, std::move(block)); page.moving_head = false;
    return true;
}
void update_indent(ObservedTextPage& page, unsigned flags, char32_t code) {
    if (flags & opener_flag) {
        if (!page.indent_widths.empty() && !page.indent_nest) return;
        std::uint32_t characters = page.lines.back().characters;
        if (page.logical_range) {
            for (std::size_t at = page.lines.size() - 1; at > 0 && page.lines[at].automatic; --at)
                characters += page.lines[at - 1].characters;
        }
        if (page.indent_range != 0 && static_cast<std::int64_t>(characters) > page.indent_range) return;
        count_bound(page.indent_widths.size() + 1);
        page.indent_widths.push_back(page.lines.back().width);
        page.indent_closers.push_back(page.indent_pairs.at(code));
    } else if (flags & closer_flag) {
        // Creation-time closer survives automatic removal of an overwide indent.
        // The native empty-tail combination is outside the verified safe domain.
        if (page.indent_widths.empty() || page.indent_closers.empty())
            throw std::invalid_argument("observed text closer after indentation fallback has no paired stack; unsupported combination");
        pop_indent(page);
    }
}
bool whitespace(char32_t code) {
    return code == 0x20 || code == 0xa0 || code == 0x1680 || (code >= 0x2000 && code <= 0x200a)
        || code == 0x202f || code == 0x205f || code == 0x3000;
}
void validate_glyph(const FontLayoutGlyph& item, char32_t code) {
    metric(item.glyph.advance, true); metric(item.glyph.bearing_x); metric(item.glyph.bearing_y);
    if (item.missing_resource) {
        const auto& g = item.glyph;
        if (item.advance_only || g.image || g.advance != 0 || g.bearing_x != 0 || g.bearing_y != 0
            || g.source.x || g.source.y || g.source.width || g.source.height
            || !std::isfinite(item.cell_height) || item.cell_height <= 0 || item.cell_height > 1000000)
            throw std::invalid_argument("observed text missing resource requires zero metrics and positive height");
        return;
    }
    if (item.advance_only) {
        if (!whitespace(code) || item.glyph.advance <= 0)
            throw std::invalid_argument("observed text advance-only requires real whitespace metrics");
        return;
    }
    const auto& glyph = item.glyph;
    const auto& image = glyph.image;
    const auto& crop = glyph.source;
    if (!image || !image->width || !image->height || image->width > 8192 || image->height > 8192
        || image->pixels.size() > 128 * 1024 * 1024
        || image->pixels.size() != std::size_t(image->width) * image->height * 4
        || crop.x < 0 || crop.y < 0 || crop.width <= 0 || crop.height <= 0
        || std::int64_t(crop.x) + crop.width > image->width
        || std::int64_t(crop.y) + crop.height > image->height)
        throw std::invalid_argument("observed text requires a real bounded glyph crop");
    for (int y = 0; y < crop.height; ++y)
        for (int x = 0; x < crop.width; ++x)
            if (image->pixels[(std::size_t(crop.y + y) * image->width + unsigned(crop.x + x)) * 4 + 3]) return;
    throw std::invalid_argument("observed text blank crop is not a drawable glyph");
}

// Rev3294 no-ruby constructor contract: comparison width excludes one kerning
// even when the last character has zero advance. Each operation rounds to f32.
struct WidthResult { float actual_width; };
WidthResult construct_width(ObservedTextBlock& block, float kerning) {
    if (block.cells.empty()) return {0};
    float main_width = 0;
    for (const auto& cell : block.cells) main_width = metric(add(main_width, cell.advance));
    const auto comparison = subtract(main_width, kerning);
    const auto gap = comparison < 0 ? divide(subtract(0, comparison), float(block.cells.size() + 1)) : 0;
    float x = gap;
    for (auto& cell : block.cells) {
        cell.local_x = metric(x);
        x = add(x, add(gap, cell.advance));
    }
    return {comparison < 0 ? 0 : metric(main_width, true)};
}
ObservedTextPage import_page(const ContinuousTextPage& page) {
    if (page.observed) return *page.observed;
    ObservedTextPage result;
    if (page.lines.empty()) throw std::invalid_argument("continuous text requires a current line");
    count_bound(page.lines.size(), maximum_lines);
    result.lines.clear();
    std::size_t cells = 0;
    // Project-only migration of preserved plain metrics. Historical characters,
    // classification and automatic/LF boundaries cannot be recovered here.
    for (std::size_t at = 0; at < page.lines.size(); ++at) {
        const auto& source = page.lines[at];
        ObservedTextLine line;
        line.width = metric(source.width, true); line.height = metric(source.height, true);
        count_bound(source.cells.size());
        cells += source.cells.size(); count_bound(cells);
        for (std::size_t i = 0; i < source.cells.size(); ++i) {
            const auto& cell = source.cells[i];
            const auto x = metric(cell.x, true);
            const auto end = i + 1 < source.cells.size() ? metric(source.cells[i + 1].x, true) : line.width;
            ObservedTextBlock block;
            block.width = metric(subtract(end, x), true); block.height = metric(cell.height, true);
            block.x = x; block.y = subtract(line.height, block.height);
            block.cells.push_back({cell.id, block.width, 0});
            line.blocks.push_back(std::move(block)); ++line.characters;
        }
        if (at + 1 < page.lines.size()) result.completed_height = metric(add(result.completed_height, line.height), true);
        result.lines.push_back(std::move(line));
    }
    return result;
}
} // namespace

ObservedTextPage::ObservedTextPage() : lines(1), head(default_head()), foot(default_foot()) {}

void configure_observed_text(ObservedTextPage& page, const ScriptTag& tag) {
    validate_page(page);
    if (tag.name != "indent" && tag.name != "wordparts" && tag.name != "prohibit" && tag.name != "indentmodify")
        throw std::invalid_argument("observed text configuration command unsupported");
    count_bound(tag.parameters.size(), 128);
    for (const auto& field : tag.parameters) {
        count_bound(field.second.size(), 16 * 1024);
        if (field.second.find('\0') != std::string::npos)
            throw std::invalid_argument("observed text configuration NUL unsupported");
        const auto& key = field.first;
        const bool allowed = (tag.name == "indent" && (key == "pair" || key == "range" || key == "nest" || key == "logicalrange"))
            || (tag.name == "wordparts" && key == "parts")
            || (tag.name == "prohibit" && (key == "head" || key == "foot"))
            || (tag.name == "indentmodify" && key == "unindent");
        if (!allowed && !event_routing_field(tag, key))
            throw std::invalid_argument("observed text configuration field unsupported: " + key);
    }
    auto next = page;
    if (tag.name == "indent") {
        const auto pairs = decode(parameter(tag, "pair"), 16 * 1024, maximum_items, false);
        next.indent_pairs.clear();
        for (std::size_t i = 0; i + 1 < pairs.size(); i += 2) next.indent_pairs[pairs[i].code] = pairs[i + 1].code;
        next.indent_range = bounded_atoi(parameter(tag, "range"));
        next.indent_nest = boolean_parameter(tag, "nest");
        next.logical_range = boolean_parameter(tag, "logicalrange");
    } else if (tag.name == "wordparts") next.wordparts = character_set(parameter(tag, "parts"));
    else if (tag.name == "prohibit") {
        next.head = character_set(parameter(tag, "head"));
        next.foot = character_set(parameter(tag, "foot"));
        if (next.head.empty()) next.head = default_head();
        if (next.foot.empty()) next.foot = default_foot();
    } else {
        const auto amount = bounded_atoi(parameter(tag, "unindent"));
        if (amount < 0) { next.indent_widths.clear(); next.indent_closers.clear(); }
        else for (int i = 0; i < amount && !next.indent_widths.empty(); ++i) pop_indent(next);
    }
    validate_page(next); page = std::move(next);
}

bool observed_text_has_content(const ObservedTextPage& page) {
    const auto characters = validate_page(page);
    if (characters || page.lines.size() != 1) return true;
    const auto& blocks = page.lines.front().blocks;
    // On the first line, wait and indent placeholders only carry geometry.
    // An accepted failed-font print is explicitly marked by its producer.
    return std::any_of(blocks.begin(), blocks.end(),
                       [](const auto& block) { return block.flags & missing_block_flag; });
}

void clear_observed_text(ObservedTextPage& page, const FontStyle& style, bool force) {
    const bool has_content = observed_text_has_content(page);
    if (!force && !has_content) return;
    const auto a = attributes(style, TextPageGeometry{});
    auto next = page;
    next.lines.clear(); next.lines.emplace_back(); next.completed_height = 0; next.ready = false;
    if (!next.indent_widths.empty()) push_line(next.lines.back(), indent_block(next.indent_widths.back(), a));
    validate_page(next); page = std::move(next);
}

TextLogicalMetrics observed_text_metrics(const ObservedTextPage& page) {
    rounding_valid();
    if (page.lines.empty()) throw std::invalid_argument("message metrics require a current logical line");
    count_bound(page.lines.size(), maximum_lines);
    count_bound(page.indent_widths.size());
    if (page.indent_widths.size() != page.indent_closers.size())
        throw std::logic_error("message metric indentation stacks disagree");
    metric(page.completed_height, true);
    TextLogicalMetrics result;
    // Mutators validate the complete topology once. The read-only consumer
    // validates only its actual operands; it need not rebuild a glyph-ID set.
    for (const auto& line : page.lines) result.width = std::max(result.width, metric(line.width, true));
    const auto& current = page.lines.back();
    metric(current.height, true); count_bound(current.characters);
    // Rev3294's height gate counts main characters, rather than ink, blocks or
    // the configured line height. Fixed explicit blank lines remain included.
    result.height = metric(add(page.completed_height, current.characters ? current.height : 0), true);
    result.line_width = current.width;
    result.indent_depth = static_cast<std::uint32_t>(page.indent_widths.size());
    return result;
}

bool linefeed_observed_text(ObservedTextPage& page, const FontStyle& style,
                           const TextPageGeometry& geometry, bool omit_blank_line) {
    validate_page(page);
    auto next = page;
    if (omit_blank_line && empty_line(next.lines.back())) {
        // The suppressed branch only turns an automatic boundary into an
        // explicit one. It preserves Ready and the one-shot prohibit state.
        next.lines.back().automatic = false;
        page = std::move(next);
        return false;
    }
    new_line(next, attributes(style, geometry), false);
    validate_page(next);
    page = std::move(next);
    return true;
}

ObservedWaitIconPlacement prepare_observed_wait_icon(ObservedTextPage& page,
        const FontStyle& style, const TextPageGeometry& geometry, float holder_width) {
    validate_page(page);
    metric(holder_width, true);
    const auto a = attributes(style, geometry);
    auto next = page;
    ObservedWaitIconPlacement result;
    result.line_index = next.lines.size() - 1;
    auto& line = next.lines.back();
    if (line.blocks.empty()) {
        // This is an actual empty layout block, with normal configured height.
        // It neither calls a font resolver nor allocates a character identity.
        push_line(line, indent_block(0, a));
        next.ready = false;
        fix(line, a);
        result.inserted_empty_block = true;
    }
    const bool overflow = !result.inserted_empty_block
        && (style.hung ? line.width : add(line.width, holder_width)) > a.width;
    result.block_index = overflow ? 0 : line.blocks.size() - 1;
    const auto& block = line.blocks[result.block_index];
    result.origin = overflow ? Point{0, block.height} : Point{block.width, 0};
    validate_page(next);
    page = std::move(next);
    return result;
}

Point observed_wait_icon_origin(const ObservedTextPage& page, const FontStyle& style,
        const TextPageGeometry& geometry, const ObservedWaitIconPlacement& placement) {
    (void)style; (void)geometry;
    const auto transform = observed_wait_icon_transform(page, placement);
    return {transform.tx, transform.ty};
}

Affine2D observed_line_transform(const ObservedTextLine& line) {
    if (!line.ready_origin_known) throw std::logic_error("line transform requires its actual Ready origin");
    const auto x = metric(line.ready_x), y = metric(line.ready_y);
    const auto anchor_x = metric(line.ready_anchor_x), anchor_y = metric(line.ready_anchor_y);
    if (!line.vertical) return {1, 0, 0, 1, x, y};
    // Ordinary vertical is the line's fixed 90-degree rotation. Its Ready
    // anchor makes the page origin the shared pivot of successive columns.
    return {0, 1, -1, 0, add(add(x, anchor_x), anchor_y),
            subtract(add(y, anchor_y), anchor_x)};
}

Affine2D observed_wait_icon_transform(const ObservedTextPage& page,
        const ObservedWaitIconPlacement& placement) {
    if (page.lines.empty()) throw std::invalid_argument("wait icon requires a current logical line");
    count_bound(page.lines.size(), maximum_lines);
    if (!page.ready) throw std::logic_error("wait icon placement requires the actual Ready page");
    if (placement.line_index >= page.lines.size()
        || placement.block_index >= page.lines[placement.line_index].blocks.size())
        throw std::logic_error("wait icon references a retired logical block");
    const auto& line = page.lines[placement.line_index];
    if (!line.ready_origin_known) throw std::logic_error("wait icon requires its actual Ready line origin");
    const auto& block = line.blocks[placement.block_index];
    Affine2D local; local.tx = metric(add(block.x, metric(placement.origin.x)));
    local.ty = metric(add(block.y, metric(placement.origin.y)));
    return compose_affine(observed_line_transform(line), local);
}

PreparedContinuousText prepare_observed_text(const TextLayoutRequest& request,
    const FontStyle& style, const TextPageGeometry& geometry,
    const ContinuousTextPage& page, const TextFontResolver& resolver,
    const TextFontBlockSelector& select_block) {
    const auto a = attributes(style, geometry);
    if (!resolver && !select_block) throw std::invalid_argument("observed text requires a real font resolver");
    if (page.generation == std::numeric_limits<std::uint64_t>::max())
        throw std::overflow_error("observed text generation exhausted");
    auto next = import_page(page);
    std::size_t blocks = 0;
    const auto old_cells = validate_page(next, &blocks);
    if (old_cells != request.existing_glyphs || request.existing_glyphs > maximum_items)
        throw std::logic_error("observed text and actual glyph owner IDs disagree");
    const auto input = decode(request.data, 64 * 1024, 8192, true);
    std::size_t main_ordinal = 0;
    for (const auto& line : next.lines) main_ordinal += line.characters;
    // Preflight the entire Push's run boundary before resolving or accepting it.
    for (std::size_t at = 0; at < input.size();) {
        const auto end = word_run_end(input, at, next.wordparts);
        if (input[end - 1].end - input[at].begin >= 1023)
            throw std::length_error("observed text wordparts run must be shorter than 1023 bytes");
        at = end;
    }
    PreparedContinuousText result;
    result.next = page;
    const Color tint{double((style.color >> 16) & 255) / 255, double((style.color >> 8) & 255) / 255,
                     double(style.color & 255) / 255, 1};
    bool missing = false;
    std::size_t operations = 0;
    for (std::size_t at = 0; at < input.size();) {
        std::optional<ObservedTextPage> reflow;
        const auto end = word_run_end(input, at, next.wordparts);
        std::vector<PreparedTextGlyph> glyphs;
        bool candidate_missing = false, append_only = false;
        if (input[at].code == U'\n') new_line(next, a, false);
        else {
            auto font = select_block ? select_block(style) : TextFontBlockSelection{resolver};
            if (font.initialized && !font.resolve)
                throw std::invalid_argument("initialized text block requires a real font resolver");
            std::map<char32_t, FontLayoutGlyph> resolved;
            candidate_missing = !font.initialized;
            ObservedTextBlock block;
            block.height = a.block_height; block.main_y = a.main_y;
            if (end == at + 1) {
                const auto code = input[at].code;
                if (!next.skip_prohibit_once) {
                    if (next.head.count(code)) block.flags |= head_flag;
                    if (next.foot.count(code)) block.flags |= foot_flag;
                }
                if (next.indent_pairs.count(code)) block.flags |= opener_flag;
                else if (!next.indent_closers.empty() && next.indent_closers.back() == code) block.flags |= closer_flag;
            }
            const auto flags = block.flags;
            for (std::size_t i = at; font.initialized && i < end; ++i) {
                const auto code = input[i].code;
                auto found = resolved.find(code);
                if (found == resolved.end()) {
                    auto value = font.resolve(code, style);
                    rounding_valid(); validate_glyph(value, code);
                    found = resolved.emplace(code, std::move(value)).first;
                }
                const auto& value = found->second;
                candidate_missing = candidate_missing || value.missing_resource;
                count_bound(old_cells + result.text.block.glyphs.size() + glyphs.size() + 1);
                auto advance = metric(value.glyph.advance, true);
                if (advance > 0) advance = metric(add(advance, metric(style.layout.kerning)));
                const auto id = request.existing_glyphs + static_cast<std::uint32_t>(result.text.block.glyphs.size() + glyphs.size());
                block.cells.push_back({id, advance, 0});
                auto glyph = value.glyph;
                if (value.advance_only) { glyph.image.reset(); glyph.source = {}; }
                // Initial pen is a project staging position; Ready supplies the final positions.
                glyphs.push_back({std::move(glyph), {a.left, a.top}, value.color_baked ? Color{} : tint,
                                  Sampling::nearest, style.alpha, value.advance_only, value.missing_resource});
                glyphs.back().birth_character = {0, 0, style.xscale, style.yscale, style.rotate};
                glyphs.back().tween_ordinal = float(main_ordinal + glyphs.size() - 1);
                glyphs.back().emphasis_glyph = value.emphasis_glyph;
                glyphs.back().emphasis_tint = value.emphasis_tint;
                glyphs.back().emphasis_solid = value.emphasis_solid;
            }
            if (candidate_missing && block.cells.empty()) block.flags |= missing_block_flag;
            const auto width = construct_width(block, metric(style.layout.kerning));
            block.width = width.actual_width;
            if (block.width > a.width) break;
            // Ordinary appends cannot discard the accepted prefix. Wrapping,
            // prohibit and indent handling can rearrange earlier blocks, so
            // keep their trial local until push_block accepts it.
            if (flags || add(next.lines.back().width, block.width) > a.width
                || add(next.completed_height, block.height) > a.height)
                reflow.emplace(next);
            append_only = !reflow;
            auto& target = reflow ? *reflow : next;
            target.skip_prohibit_once = false;
            if (!push_block(target, std::move(block), a, operations)) break;
            update_indent(target, flags, input[at].code);
            if (font.accept) font.accept();
        }
        // On a direct append the rest of the validated page is untouched.
        // This block's metrics were built with metric(), and its dense IDs
        // extend the admitted prefix. Charge the new block at the same point.
        if (append_only) count_bound(++blocks);
        else validate_page(reflow ? *reflow : next, &blocks);
        if (reflow) next = std::move(*reflow);
        missing = missing || candidate_missing;
        result.text.block.glyphs.insert(result.text.block.glyphs.end(),
            std::make_move_iterator(glyphs.begin()), std::make_move_iterator(glyphs.end()));
        main_ordinal += glyphs.size();
        result.text.accepted_bytes = input[end - 1].end;
        at = end;
    }
    if (!request.data.empty() && !result.text.accepted_bytes)
        result.text.disposition = !old_cells && page.lines.size() == 1 && next.lines.size() == 1
            ? TextPushDisposition::cannot_fit : TextPushDisposition::overflow;
    else if (result.text.accepted_bytes < request.data.size()) result.text.disposition = TextPushDisposition::overflow;
    if (result.text.accepted_bytes) ++result.next.generation;
    if (result.text.accepted_bytes && missing
        && std::all_of(result.text.block.glyphs.begin(), result.text.block.glyphs.end(),
                       [](const auto& g) { return g.missing_font; }))
        result.text.block.missing_font = MissingFontBlockMetrics{0, a.block_height};
    result.next.observed = std::make_shared<const ObservedTextPage>(std::move(next));
    return result;
}

FontStyle ruby_font_style(const FontStyle& style) {
    auto result = style;
    result.face = style.ruby_face;
    result.size = style.layout.ruby_size.value_or(0);
    result.shadow = style.ruby_shadow; result.outline = style.ruby_outline;
    result.layout.kerning = style.layout.ruby_kerning;
    return result;
}

PreparedContinuousText prepare_observed_ruby(const TextLayoutRequest& request,
        std::string_view ruby, const FontStyle& style, const TextPageGeometry& geometry,
        const ContinuousTextPage& page, const TextFontResolver& main_resolver,
        const TextFontResolver& ruby_resolver, const TextFontBlockSelector& select_main,
        const TextFontBlockSelector& select_ruby) {
    const auto a = attributes(style, geometry);
    if (!main_resolver && !select_main) throw std::invalid_argument("ruby requires an actual main font resolver");
    if (page.generation == UINT64_MAX) throw std::overflow_error("ruby layout generation exhausted");
    auto next = import_page(page);
    const auto old_cells = validate_page(next);
    if (old_cells != request.existing_glyphs)
        throw std::logic_error("ruby layout and actual character owner IDs disagree");
    const auto main = decode(request.data, 64 * 1024, maximum_items, true);
    const auto annotation = decode(ruby, 64 * 1024, maximum_items, true);
    const auto newline = [](const auto& input) {
        return std::any_of(input.begin(), input.end(), [](const auto& scalar) { return scalar.code == U'\n'; });
    };
    PreparedContinuousText result; result.next = page;
    if (main.empty()) return result;
    if (main.size() == 1 && main.front().code == U'\n') {
        new_line(next, a, false); result.text.accepted_bytes = request.data.size();
        ++result.next.generation;
        result.next.observed = std::make_shared<const ObservedTextPage>(std::move(next));
        return result;
    }
    if (newline(main) || newline(annotation))
        throw std::invalid_argument("ruby supports a single ordinary block without embedded linefeeds");
    const auto ruby_style = ruby_font_style(style);
    const bool has_ruby = ruby_style.size && !annotation.empty();
    if (has_ruby && !ruby_resolver && !select_ruby)
        throw std::invalid_argument("ruby requires an actual annotation font resolver");
    ObservedTextBlock block; block.height = a.block_height; block.main_y = a.main_y;
    block.ruby_y = metric(style.layout.space_top.value_or(0));
    if (main.size() == 1) {
        const auto code = main.front().code;
        if (!next.skip_prohibit_once) {
            if (next.head.count(code)) block.flags |= head_flag;
            if (next.foot.count(code)) block.flags |= foot_flag;
        }
        if (next.indent_pairs.count(code)) block.flags |= opener_flag;
        else if (!next.indent_closers.empty() && next.indent_closers.back() == code) block.flags |= closer_flag;
    }
    next.skip_prohibit_once = false;
    std::size_t main_ordinal = 0;
    for (const auto& line : next.lines) main_ordinal += line.characters;
    const Color tint{double((style.color >> 16) & 255) / 255, double((style.color >> 8) & 255) / 255,
                     double(style.color & 255) / 255, 1};
    const auto append = [&](const auto& scalars, const FontStyle& font, const TextFontResolver& resolver,
                            std::vector<ObservedTextCell>& cells) {
        std::map<char32_t, FontLayoutGlyph> resolved;
        for (const auto& scalar : scalars) {
            auto found = resolved.find(scalar.code);
            if (found == resolved.end()) {
                auto value = resolver(scalar.code, font);
                rounding_valid(); validate_glyph(value, scalar.code);
                found = resolved.emplace(scalar.code, std::move(value)).first;
            }
            const auto& value = found->second;
            count_bound(old_cells + result.text.block.glyphs.size() + 1);
            auto advance = metric(value.glyph.advance, true);
            if (advance > 0) advance = metric(add(advance, metric(font.layout.kerning)));
            cells.push_back({request.existing_glyphs + std::uint32_t(result.text.block.glyphs.size()), advance, 0});
            auto glyph = value.glyph;
            if (value.advance_only) { glyph.image.reset(); glyph.source = {}; }
            result.text.block.glyphs.push_back({std::move(glyph), {a.left, a.top},
                value.color_baked ? Color{} : tint, Sampling::nearest, font.alpha, value.advance_only, value.missing_resource});
            result.text.block.glyphs.back().birth_character = {0, 0, font.xscale, font.yscale, font.rotate};
            result.text.block.glyphs.back().emphasis_glyph = value.emphasis_glyph;
            result.text.block.glyphs.back().emphasis_tint = value.emphasis_tint;
            result.text.block.glyphs.back().emphasis_solid = value.emphasis_solid;
        }
    };
    auto main_font = select_main ? select_main(style) : TextFontBlockSelection{main_resolver};
    if (main_font.initialized) {
        if (!main_font.resolve) throw std::invalid_argument("ruby main block has no font resolver");
        append(main, style, main_font.resolve, block.cells);
    }
    TextFontBlockSelection ruby_font;
    if (has_ruby) {
        ruby_font = select_ruby ? select_ruby(ruby_style) : TextFontBlockSelection{ruby_resolver};
        if (ruby_font.initialized) {
            if (!ruby_font.resolve) throw std::invalid_argument("ruby annotation block has no font resolver");
            append(annotation, ruby_style, ruby_font.resolve, block.ruby_cells);
        }
    }
    const auto sum = [](const auto& cells) {
        float result = 0;
        for (const auto& cell : cells) result = metric(add(result, cell.advance));
        return result;
    };
    if (block.ruby_cells.empty()) block.width = construct_width(block, metric(style.layout.kerning)).actual_width;
    else {
        const auto main_sum = sum(block.cells), ruby_sum = sum(block.ruby_cells);
        const auto main_width = subtract(main_sum, block.cells.empty() ? 0 : metric(style.layout.kerning));
        const auto ruby_width = subtract(ruby_sum, metric(style.layout.ruby_kerning));
        block.width = metric(main_width < ruby_width ? ruby_sum : main_sum, true);
        const auto distribute = [](auto& cells, float gap) {
            float x = gap;
            for (auto& cell : cells) { cell.local_x = metric(x); x = add(x, add(gap, cell.advance)); }
        };
        distribute(block.cells, main_width < ruby_width
            ? divide(subtract(ruby_width, main_width), float(block.cells.size() + 1)) : 0);
        distribute(block.ruby_cells, ruby_width < main_width
            ? divide(subtract(main_width, ruby_width), float(block.ruby_cells.size() + 1)) : 0);
    }
    for (std::size_t i = 0; i < block.cells.size(); ++i)
        result.text.block.glyphs[i].tween_ordinal = float(main_ordinal + i);
    if (!block.ruby_cells.empty()) {
        const auto step = divide(float(block.cells.size()), float(block.ruby_cells.size()));
        float ordinal = float(main_ordinal);
        for (std::size_t i = 0; i < block.ruby_cells.size(); ++i) {
            result.text.block.glyphs[block.cells.size() + i].tween_ordinal = ordinal;
            result.text.block.glyphs[block.cells.size() + i].ruby_annotation = true;
            ordinal = add(ordinal, step);
        }
    }
    const auto flags = block.flags;
    if (block.cells.empty() && block.ruby_cells.empty()) block.flags |= missing_block_flag;
    std::size_t operations = 0;
    if (block.width > a.width || !push_block(next, std::move(block), a, operations)) {
        result.text.block.glyphs.clear();
        result.text.disposition = !old_cells && page.lines.size() == 1 && next.lines.size() == 1
            ? TextPushDisposition::cannot_fit : TextPushDisposition::overflow;
        return result;
    }
    update_indent(next, flags, main.front().code);
    validate_page(next);
    if (main_font.accept) main_font.accept();
    if (has_ruby && ruby_font.accept) ruby_font.accept();
    result.text.accepted_bytes = request.data.size(); ++result.next.generation;
    if (std::all_of(result.text.block.glyphs.begin(), result.text.block.glyphs.end(),
                       [](const auto& glyph) { return glyph.missing_font; }))
        result.text.block.missing_font = MissingFontBlockMetrics{0, a.block_height};
    result.next.observed = std::make_shared<const ObservedTextPage>(std::move(next));
    return result;
}

std::vector<TextGlyphPosition> ready_observed_text(ObservedTextPage& page,
    const FontStyle& style, const TextPageGeometry& geometry) {
    validate_page(page);
    if (page.ready) return {};
    const auto a = attributes(style, geometry);
    auto next = page;
    if (!next.lines.back().blocks.empty()) fix(next.lines.back(), a);
    std::vector<TextGlyphPosition> positions;
    float top = 0;
    for (auto& line : next.lines) {
        const auto line_y = add(a.top, top);
        line.ready_x = a.left; line.ready_y = metric(line_y); line.ready_origin_known = true;
        line.ready_anchor_x = subtract(a.left, line.ready_x); line.ready_anchor_y = subtract(a.top, line.ready_y);
        Affine2D from_absolute; from_absolute.tx = -line.ready_x; from_absolute.ty = -line.ready_y;
        const auto layout = compose_affine(observed_line_transform(line), from_absolute);
        for (const auto& block : line.blocks) {
            const auto block_x = add(a.left, block.x), block_y = add(line_y, block.y);
            for (const auto& cell : block.cells)
                positions.push_back({cell.id, {metric(add(block_x, cell.local_x)), metric(add(block_y, block.main_y))}, layout});
            for (const auto& cell : block.ruby_cells)
                positions.push_back({cell.id, {metric(add(block_x, cell.local_x)), metric(add(block_y, block.ruby_y))}, layout});
        }
        top = metric(add(top, line.height), true);
    }
    next.ready = true; validate_page(next); page = std::move(next);
    return positions;
}

bool observed_font_layout(const FontStyle& style) noexcept {
    const auto& p = style.layout;
    return p.left.has_value() || p.top.has_value() || p.width.has_value() || p.height.has_value()
        || p.ruby_size.has_value() || p.space_top.has_value() || p.space_middle.has_value()
        || p.space_bottom.has_value() || p.align.has_value() || p.kerning != 0 || p.ruby_kerning != 0
        || style.hung || style.shadow != 0 || style.outline != 0 || style.ruby_shadow != 0
        || style.ruby_outline != 0 || !style.ruby_face.empty() || style.vertical || style.alpha != 1
        || style.rotate != 0 || style.xscale != 1 || style.yscale != 1;
}
} // namespace selenis
