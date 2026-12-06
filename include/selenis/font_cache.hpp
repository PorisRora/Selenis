// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "contracts.hpp"
#include "font_state.hpp"
#include "resources.hpp"
#include "scene.hpp"
#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {
struct FontKey {
    std::string property;
    std::array<std::uint32_t, 8> words{};
    bool operator<(const FontKey& other) const noexcept;
};
struct FontGlyphRecord {
    FontKey key;
    std::int32_t atlas_index = 0;
    double bearing_x = 0, bearing_y = 0, advance = 0;
    PixelRect source;
};
struct FontCacheIndex { std::vector<FontGlyphRecord> records; };
struct FontCacheLimits {
    std::size_t max_index_bytes = 8 * 1024 * 1024;
    std::size_t max_records = 16384;
    std::size_t max_key_bytes = 4096;
    std::size_t max_directory_frames = 16384;
    std::size_t max_directory_fields = 65536;
    std::size_t max_glyphs = 16384;
    std::size_t max_atlases = 64;
    std::size_t max_rgba_bytes = 128 * 1024 * 1024;
    ImageLimits image;
};
struct FontGlyph {
    std::shared_ptr<const RgbaImage> image;
    double bearing_x = 0, bearing_y = 0, advance = 0;
    PixelRect source;
};
struct FontCacheStats {
    std::size_t glyphs = 0, atlases = 0, rgba_bytes = 0;
};
struct FontRestoreResult {
    std::size_t records = 0, loaded_atlases = 0;
    FontCacheStats cache;
};
// Rev3294 mode-0 sequential records, bounded directory metadata and integral crops.
FontCacheIndex decode_font_cache_index(std::string_view bytes, FontCacheLimits limits = {});
// Ordinary Unicode Print's exact name and eight uint32 words. This pure key
// builder does not select a backend; the actual resolver guards selection first.
FontKey font_cache_key(const FontStyle& style, char32_t code);
// Shared atlas/crop/bearing consumer. This is not native font selection/layout.
SceneNode font_glyph_node(const FontGlyph& glyph, Point pen = {}, Color tint = {},
                         Sampling sampling = Sampling::linear);

class FontCache final {
public:
    explicit FontCache(FontCacheLimits limits = {});
    FontCache(const FontCache&) = delete;
    FontCache& operator=(const FontCache&) = delete;
    // Prefix names prefix0.png, prefix1.png, ... and prefixindex.dat.
    // Merge/replace exact keys only after complete validation; errors retain cache.
    FontRestoreResult restore(const Resources& resources, std::string_view prefix);
    std::optional<FontGlyph> find(const FontKey& key) const;
    FontCacheStats stats() const;
    void clear();
private:
    FontCacheLimits limits_;
    std::map<FontKey, FontGlyph> glyphs_;
    bool restoring_ = false;
};
} // namespace selenis
