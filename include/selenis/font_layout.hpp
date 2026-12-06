// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "text_layers.hpp"
#include <functional>
#include <memory>
#include <string>

namespace selenis {
struct ObservedTextPage;
using FontLayoutGlyphResolver = std::function<FontLayoutGlyph(char32_t, unsigned)>;
using FontLayoutKeyResolver = std::function<FontKey(char32_t, unsigned)>;
struct FontLayoutLimits {
    std::size_t max_input_bytes = 64 * 1024;
    std::size_t max_scalars = 8192;
    std::size_t max_glyphs = 2048;
    std::size_t max_atlases = 64;
    std::size_t max_rgba_bytes = 128 * 1024 * 1024;
    unsigned max_pixel_size = 512;
};
struct FontLayoutStyle {
    unsigned pixel_size = 24;
    double width = 640, height = 240;
    double baseline = 24, line_height = 30;
    Point origin;
    Color tint;
    Sampling sampling = Sampling::nearest;
};
struct FontLayoutCursor { double x = 0; std::uint32_t line = 0; };
struct PreparedFontLayout {
    TextLayoutResult text;
    FontLayoutCursor next;
    std::size_t consumed_scalars = 0;
};
struct FontLayoutContext { FontLayoutStyle style; FontLayoutCursor cursor; };
using FontLayoutContextProvider = std::function<FontLayoutContext(const TextLayoutRequest&)>;

// Exact explicit keys only; no inferred native property bits or size scaling.
FontLayoutGlyphResolver font_cache_layout_resolver(
    std::shared_ptr<const FontCache> cache, FontLayoutKeyResolver keys);

// Stages a complete owned block. Does not publish text, update a cursor, or
// mutate FontCache. Resolvers and context are serial embedding contracts.
class FontLayout final {
public:
    explicit FontLayout(FontLayoutGlyphResolver resolver, FontLayoutLimits limits = {});
    PreparedFontLayout prepare(const TextLayoutRequest& request, const FontLayoutStyle& style,
                               FontLayoutCursor cursor = {}) const;
private:
    FontLayoutGlyphResolver resolver_;
    FontLayoutLimits limits_;
};
// The context must reflect committed per-message state; it must not advance
// state before TextLayers publishes. No unannounced cross-block cursor cache.
TextLayoutProvider make_font_layout_provider(std::shared_ptr<const FontLayout> layout,
                                            FontLayoutContextProvider context);

struct ContinuousTextCell { std::uint32_t id = 0; double x = 0, height = 0; };
struct ContinuousTextLine {
    double width = 0, height = 0;
    std::vector<ContinuousTextCell> cells;
};
struct ContinuousTextPage {
    std::vector<ContinuousTextLine> lines{1};
    std::uint64_t generation = 0;
    std::shared_ptr<const ObservedTextPage> observed;
};
struct PreparedContinuousText {
    TextLayoutResult text;
    ContinuousTextPage next;
    std::vector<TextGlyphPosition> positions;
};
// Pure candidate from committed line state; no external cursor mutation.
PreparedContinuousText prepare_continuous_text(const TextLayoutRequest& request,
    const FontStyle& style, const TextPageGeometry& geometry,
    const ContinuousTextPage& page, const TextFontResolver& resolver);
} // namespace selenis
