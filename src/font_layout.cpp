// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/font_layout.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
bool whitespace(char32_t code) {
    return code == 0x20 || code == 0xa0 || code == 0x1680 || (code >= 0x2000 && code <= 0x200a)
        || code == 0x202f || code == 0x205f || code == 0x3000;
}
void limits_valid(const FontLayoutLimits& value) {
    if (!value.max_input_bytes || value.max_input_bytes > 64 * 1024
        || !value.max_scalars || value.max_scalars > 8192
        || !value.max_glyphs || value.max_glyphs > 2048
        || !value.max_atlases || value.max_atlases > 2048
        || !value.max_rgba_bytes || value.max_rgba_bytes > 128 * 1024 * 1024
        || !value.max_pixel_size || value.max_pixel_size > 512)
        throw std::invalid_argument("font-layout budgets exceed project bounds");
}
struct Scalar { char32_t code; std::size_t begin, end; };
std::vector<Scalar> scalars(std::string_view text, const FontLayoutLimits& limits) {
    if (text.size() > limits.max_input_bytes) throw std::length_error("font-layout input budget exceeded");
    std::vector<Scalar> result;
    for (std::size_t at = 0; at < text.size();) {
        const auto begin = at;
        const auto first = static_cast<unsigned char>(text[at++]);
        char32_t code = first;
        unsigned count = 0;
        char32_t minimum = 0;
        if (first >= 0xc2 && first <= 0xdf) { code = first & 31; count = 1; minimum = 0x80; }
        else if (first >= 0xe0 && first <= 0xef) { code = first & 15; count = 2; minimum = 0x800; }
        else if (first >= 0xf0 && first <= 0xf4) { code = first & 7; count = 3; minimum = 0x10000; }
        else if (first >= 0x80) throw std::invalid_argument("font-layout malformed UTF-8 leader");
        if (count > text.size() - at) throw std::invalid_argument("font-layout truncated UTF-8");
        for (unsigned i = 0; i < count; ++i) {
            const auto next = static_cast<unsigned char>(text[at++]);
            if ((next & 0xc0) != 0x80) throw std::invalid_argument("font-layout malformed UTF-8 continuation");
            code = (code << 6) | (next & 63);
        }
        if (code < minimum || code > 0x10ffff || (code >= 0xd800 && code <= 0xdfff))
            throw std::invalid_argument("font-layout invalid Unicode scalar");
        if (code == U'\r') {
            if (at == text.size() || text[at] != '\n') throw std::invalid_argument("font-layout bare CR unsupported");
            ++at;
            code = U'\n';
        }
        if ((code < 32 && code != U'\n') || (code >= 0x7f && code <= 0x9f))
            throw std::invalid_argument("font-layout control character unsupported");
        if (code == 0x200c || code == 0x200d || (code >= 0xfe00 && code <= 0xfe0f)
            || (code >= 0xe0100 && code <= 0xe01ef))
            throw std::invalid_argument("font-layout shaping/variation sequence unsupported");
        if (result.size() >= limits.max_scalars) throw std::length_error("font-layout scalar budget exceeded");
        result.push_back({code, begin, at});
    }
    return result;
}
void style_valid(const FontLayoutStyle& style, FontLayoutCursor cursor, const FontLayoutLimits& limits) {
    if (!style.pixel_size || style.pixel_size > limits.max_pixel_size)
        throw std::invalid_argument("font-layout pixel size out of bounds");
    for (auto value : {style.width, style.height, style.baseline, style.line_height})
        if (!std::isfinite(value) || value <= 0 || value > 1000000)
            throw std::invalid_argument("font-layout dimensions must be finite and positive");
    if (style.line_height < 1 || style.baseline > style.line_height || !std::isfinite(cursor.x) || cursor.x < 0 || cursor.x > style.width
        || !std::isfinite(style.origin.x) || !std::isfinite(style.origin.y)
        || std::abs(style.origin.x) > 1000000 || std::abs(style.origin.y) > 1000000)
        throw std::invalid_argument("font-layout cursor/origin/baseline invalid");
    validate_color(style.tint);
    validate_sampling(style.sampling);
}
bool ink(const FontGlyph& glyph) {
    (void)font_glyph_node(glyph);
    for (int y = 0; y < glyph.source.height; ++y)
        for (int x = 0; x < glyph.source.width; ++x) {
            const auto at = (std::size_t(y + glyph.source.y) * glyph.image->width + unsigned(x + glyph.source.x)) * 4 + 3;
            if (glyph.image->pixels[at]) return true;
        }
    return false;
}
void glyph_valid(const FontLayoutGlyph& item, char32_t code) {
    if (!std::isfinite(item.glyph.advance) || item.glyph.advance < 0 || item.glyph.advance > 1000000)
        throw std::invalid_argument("font-layout advance invalid");
    if (item.missing_resource) {
        const auto& g = item.glyph;
        if (item.advance_only || g.image || g.advance != 0 || g.bearing_x != 0 || g.bearing_y != 0
            || g.source.x || g.source.y || g.source.width || g.source.height
            || !std::isfinite(item.cell_height) || item.cell_height <= 0 || item.cell_height > 1000000)
            throw std::invalid_argument("font-layout missing resource requires zero metrics and positive height");
    } else if (item.advance_only) {
        if (!whitespace(code) || item.glyph.advance <= 0)
            throw std::invalid_argument("font-layout advance-only is restricted to real whitespace metrics");
        if (item.glyph.image) (void)font_glyph_node(item.glyph);
    } else if (!ink(item.glyph)) {
        throw std::invalid_argument("font-layout blank glyph is not a drawable capability");
    }
}
} // namespace

FontLayoutGlyphResolver font_cache_layout_resolver(std::shared_ptr<const FontCache> cache,
                                                  FontLayoutKeyResolver keys) {
    if (!cache || !keys) throw std::invalid_argument("font-layout cache and explicit key resolver required");
    return [cache = std::move(cache), keys = std::move(keys)](char32_t code, unsigned size) {
        auto glyph = cache->find(keys(code, size));
        if (!glyph) throw std::invalid_argument("font-layout exact character/size cache key missing");
        return FontLayoutGlyph{std::move(*glyph), whitespace(code)};
    };
}
FontLayout::FontLayout(FontLayoutGlyphResolver resolver, FontLayoutLimits limits)
    : resolver_(std::move(resolver)), limits_(limits) {
    limits_valid(limits_);
    if (!resolver_) throw std::invalid_argument("font-layout requires a real glyph resolver");
}
PreparedFontLayout FontLayout::prepare(const TextLayoutRequest& request, const FontLayoutStyle& style,
                                       FontLayoutCursor cursor) const {
    style_valid(style, cursor, limits_);
    const auto input = scalars(request.data, limits_); // Preflight even the unconsumed suffix.
    if (request.existing_glyphs > limits_.max_glyphs)
        throw std::length_error("font-layout existing glyph count exceeds budget");
    PreparedFontLayout result;
    result.next = cursor;
    std::map<char32_t, FontLayoutGlyph> resolved;
    std::set<const RgbaImage*> images;
    std::size_t bytes = 0;
    const auto fits_line = [&](std::uint32_t line) { return (double(line) + 1) * style.line_height <= style.height; };
    for (const auto& unit : input) {
        if (!fits_line(result.next.line)) break;
        auto next = result.next;
        if (unit.code == U'\n') {
            if (!fits_line(next.line + 1)) break;
            ++next.line; next.x = 0;
        } else {
            auto found = resolved.find(unit.code);
            if (found == resolved.end()) {
                auto item = resolver_(unit.code, style.pixel_size);
                glyph_valid(item, unit.code);
                if (item.glyph.image && images.insert(item.glyph.image.get()).second) {
                    if (images.size() > limits_.max_atlases || item.glyph.image->pixels.size() > limits_.max_rgba_bytes - bytes)
                        throw std::length_error("font-layout atlas/pixel budget exceeded");
                    bytes += item.glyph.image->pixels.size();
                }
                found = resolved.emplace(unit.code, std::move(item)).first;
            }
            const auto& item = found->second;
            const auto& glyph = item.glyph;
            const auto right = [&](double x) {
                return std::max(x + glyph.advance, item.advance_only ? x : x + glyph.bearing_x + glyph.source.width);
            };
            if (right(next.x) > style.width) {
                if (next.x == 0 || !fits_line(next.line + 1)) break;
                ++next.line; next.x = 0;
                if (right(0) > style.width) break;
            }
            if (!item.advance_only) {
                const double y = style.baseline + double(next.line) * style.line_height;
                if (next.x + glyph.bearing_x < 0 || y + glyph.bearing_y < 0
                    || y + glyph.bearing_y + glyph.source.height > style.height) break;
                if (result.text.block.glyphs.size() >= limits_.max_glyphs - request.existing_glyphs)
                    throw std::length_error("font-layout drawable glyph budget exceeded");
                const Point pen{style.origin.x + next.x, style.origin.y + y};
                (void)font_glyph_node(glyph, pen, style.tint, style.sampling);
                result.text.block.glyphs.push_back({glyph, pen,
                                                   style.tint, style.sampling, 1});
            } else {
                auto logical = glyph;
                logical.image.reset(); logical.source = {};
                result.text.block.glyphs.push_back({logical,
                    {style.origin.x + next.x, style.origin.y + style.baseline + double(next.line) * style.line_height},
                    style.tint, style.sampling, 1, true});
            }
            next.x += glyph.advance;
        }
        result.next = next;
        result.text.accepted_bytes = unit.end;
        ++result.consumed_scalars;
    }
    if (!request.data.empty() && !result.text.accepted_bytes) {
        result = {};
        result.next = cursor;
        result.text.disposition = TextPushDisposition::cannot_fit;
    } else if (result.text.accepted_bytes < request.data.size()) {
        result.text.disposition = TextPushDisposition::overflow;
    }
    return result;
}

PreparedContinuousText prepare_continuous_text(const TextLayoutRequest& request,
    const FontStyle& style, const TextPageGeometry& geometry,
    const ContinuousTextPage& page, const TextFontResolver& resolver) {
    for (auto v : {geometry.width, geometry.height})
        if (!std::isfinite(v) || v <= 0 || v > 1000000)
            throw std::invalid_argument("continuous text dimensions invalid");
    if (!std::isfinite(geometry.line_spacing) || geometry.line_spacing < 0 || geometry.line_spacing > 1000000
        || !std::isfinite(geometry.origin.x) || !std::isfinite(geometry.origin.y)
        || std::abs(geometry.origin.x) > 1000000 || std::abs(geometry.origin.y) > 1000000
        || !style.size || style.size > 512 || !resolver || page.lines.empty() || page.lines.size() > 1024)
        throw std::invalid_argument("continuous text geometry/font/state invalid");
    if (page.generation == std::numeric_limits<std::uint64_t>::max())
        throw std::overflow_error("continuous text generation exhausted");
    const auto input = scalars(request.data, FontLayoutLimits{});
    PreparedContinuousText result;
    result.next = page;
    std::size_t cells = 0;
    double y = 0;
    for (std::size_t i = 0; i < page.lines.size(); ++i) {
        const auto& line = page.lines[i];
        if (!std::isfinite(line.width) || line.width < 0 || line.width > geometry.width
            || !std::isfinite(line.height) || line.height < 0 || line.height > geometry.height)
            throw std::invalid_argument("continuous text line state invalid");
        cells += line.cells.size();
        if (i + 1 < page.lines.size()) y += line.height + geometry.line_spacing;
    }
    if (cells != request.existing_glyphs || cells > 2048)
        throw std::logic_error("continuous text and owned logical IDs disagree");
    const auto tint = Color{double((style.color >> 16) & 255) / 255,
                            double((style.color >> 8) & 255) / 255, double(style.color & 255) / 255, 1};
    std::map<char32_t, FontLayoutGlyph> resolved;
    bool missing = false;
    for (const auto& unit : input) {
        auto candidate = result.next; // No partial line mutation on normal rejection.
        auto* line = &candidate.lines.back();
        if (unit.code == U'\n') {
            const auto height = std::max(line->height, double(style.size));
            if (y + height + geometry.line_spacing + style.size > geometry.height) break;
            if (candidate.lines.size() >= 1024) throw std::length_error("continuous line budget exceeded");
            line->height = height;
            y += height + geometry.line_spacing;
            candidate.lines.emplace_back();
        } else {
            auto found = resolved.find(unit.code);
            if (found == resolved.end()) {
                auto value = resolver(unit.code, style);
                glyph_valid(value, unit.code);
                found = resolved.emplace(unit.code, std::move(value)).first;
            }
            const auto& value = found->second;
            const auto height = value.cell_height == 0 ? double(style.size) : value.cell_height;
            if (!std::isfinite(height) || height <= 0 || height > 1000000)
                throw std::invalid_argument("continuous text block height invalid");
            if (value.glyph.advance > geometry.width) break;
            auto next_y = y;
            if (line->width + value.glyph.advance > geometry.width) {
                if (candidate.lines.size() >= 1024) throw std::length_error("continuous line budget exceeded");
                next_y += line->height + geometry.line_spacing;
                candidate.lines.emplace_back(); line = &candidate.lines.back();
            }
            if (next_y + std::max(line->height, height) > geometry.height) break;
            missing = missing || value.missing_resource;
            if (cells + result.text.block.glyphs.size() >= 2048)
                throw std::length_error("continuous logical character budget exceeded");
            const auto id = request.existing_glyphs + static_cast<std::uint32_t>(result.text.block.glyphs.size());
            auto glyph = value.glyph;
            if (value.advance_only) { glyph.image.reset(); glyph.source = {}; }
            result.text.block.glyphs.push_back({glyph, {}, value.color_baked ? Color{} : tint,
                                              Sampling::nearest, 1, value.advance_only, value.missing_resource});
            line->cells.push_back({id, line->width, height});
            line->width += glyph.advance; line->height = std::max(line->height, height);
            y = next_y;
        }
        result.next = std::move(candidate);
        result.text.accepted_bytes = unit.end;
    }
    if (!request.data.empty() && !result.text.accepted_bytes) {
        // A full previous page is overflow; a first item wider/taller than an
        // empty page is cannot-fit and must never enqueue itself forever.
        const bool empty = page.lines.size() == 1 && page.lines[0].height == 0 && !cells;
        result.text.disposition = empty ? TextPushDisposition::cannot_fit : TextPushDisposition::overflow;
    } else if (result.text.accepted_bytes < request.data.size()) result.text.disposition = TextPushDisposition::overflow;
    double top = 0;
    for (const auto& line : result.next.lines) {
        for (const auto& cell : line.cells) {
            const Point position{geometry.origin.x + cell.x, geometry.origin.y + top + line.height - cell.height};
            if (cell.id < request.existing_glyphs) result.positions.push_back({cell.id, position});
            else result.text.block.glyphs.at(cell.id - request.existing_glyphs).pen = position;
        }
        top += line.height + geometry.line_spacing;
    }
    if (result.text.accepted_bytes) ++result.next.generation;
    if (result.text.accepted_bytes && missing
        && std::all_of(result.text.block.glyphs.begin(), result.text.block.glyphs.end(),
                       [](const auto& g) { return g.missing_font; }))
        result.text.block.missing_font = MissingFontBlockMetrics{0, double(style.size)};
    return result;
}
TextLayoutProvider make_font_layout_provider(std::shared_ptr<const FontLayout> layout,
                                            FontLayoutContextProvider context) {
    if (!layout || !context) throw std::invalid_argument("font-layout provider requires layout and committed context");
    return [layout = std::move(layout), context = std::move(context)](const TextLayoutRequest& request) {
        const auto current = context(request);
        return layout->prepare(request, current.style, current.cursor).text;
    };
}
} // namespace selenis
