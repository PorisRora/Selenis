// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/font_cache.hpp"
#include "font_glyph_validation.hpp"
#include <cmath>
#include <cstring>
#include <limits>
#include <set>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
void validate_limits(const FontCacheLimits& limits) {
    if (limits.max_index_bytes < 12 || !limits.max_records || !limits.max_key_bytes
        || !limits.max_directory_frames || !limits.max_directory_fields
        || !limits.max_glyphs || !limits.max_atlases || !limits.max_rgba_bytes
        || limits.max_atlases > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        throw std::invalid_argument("font-cache budgets must be positive and representable");
}
class Reader {
public:
    explicit Reader(std::string_view bytes) : bytes_(bytes) {}
    std::uint32_t word() {
        const auto data = take(4);
        std::uint32_t result = 0;
        for (unsigned i = 0; i < 4; ++i)
            result |= std::uint32_t(static_cast<unsigned char>(data[i])) << (i * 8);
        return result;
    }
    double metric() {
        static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559,
                      "font index requires IEEE-754 binary32");
        const auto bits = word();
        float value;
        std::memcpy(&value, &bits, sizeof(value));
        if (!std::isfinite(value) || std::abs(value) > 1000000.0f)
            throw std::invalid_argument("font metric must be finite and within +/-1000000");
        return value;
    }
    std::string_view take(std::size_t size) {
        if (size > bytes_.size() - cursor_)
            throw std::invalid_argument("truncated font-cache index");
        const auto result = bytes_.substr(cursor_, size);
        cursor_ += size;
        return result;
    }
    bool finished() const noexcept { return cursor_ == bytes_.size(); }
    std::size_t remaining() const noexcept { return bytes_.size() - cursor_; }
private:
    std::string_view bytes_;
    std::size_t cursor_ = 0;
};
FontCacheStats statistics(const std::map<FontKey, FontGlyph>& glyphs,
                          const FontCacheLimits& limits) {
    FontCacheStats result;
    result.glyphs = glyphs.size();
    if (result.glyphs > limits.max_glyphs)
        throw std::length_error("font-cache glyph budget exceeded");
    std::set<const RgbaImage*> images;
    for (const auto& entry : glyphs) {
        if (!images.insert(entry.second.image.get()).second) continue;
        if (++result.atlases > limits.max_atlases)
            throw std::length_error("font-cache live atlas budget exceeded");
        const auto bytes = entry.second.image->pixels.size();
        if (bytes > limits.max_rgba_bytes - result.rgba_bytes)
            throw std::length_error("font-cache live pixel budget exceeded");
        result.rgba_bytes += bytes;
    }
    return result;
}
void validate_glyph(const FontGlyph& glyph) {
    if (!glyph.image || !glyph.image->width || !glyph.image->height
        || glyph.source.x < 0 || glyph.source.y < 0
        || glyph.source.width <= 0 || glyph.source.height <= 0
        || std::uint64_t(glyph.source.x) + unsigned(glyph.source.width) > glyph.image->width
        || std::uint64_t(glyph.source.y) + unsigned(glyph.source.height) > glyph.image->height)
        throw std::invalid_argument("font glyph requires a valid atlas and in-bounds crop");
    const auto pixel_count = std::uint64_t(glyph.image->width) * glyph.image->height;
    if (pixel_count > std::numeric_limits<std::size_t>::max() / 4
        || glyph.image->pixels.size() != static_cast<std::size_t>(pixel_count) * 4)
        throw std::invalid_argument("font atlas RGBA extent is invalid");
    for (const auto metric : {glyph.bearing_x, glyph.bearing_y, glyph.advance})
        if (!std::isfinite(metric) || std::abs(metric) > 1000000)
            throw std::invalid_argument("font glyph metric is invalid");
}
}

bool FontKey::operator<(const FontKey& other) const noexcept {
    return property < other.property || (property == other.property && words < other.words);
}
FontKey font_cache_key(const FontStyle& style, char32_t code) {
    validate_font_style(style);
    if (code > 0x10ffff || (code >= 0xd800 && code <= 0xdfff))
        throw std::invalid_argument("font-cache print key requires an ordinary Unicode scalar");
    return {style.face, {style.size, style.shadow, style.outline, style.color,
        style.shadow_color, style.outline_color, style.flags, std::uint32_t(code)}};
}
FontCacheIndex decode_font_cache_index(std::string_view bytes, FontCacheLimits limits) {
    validate_limits(limits);
    if (bytes.size() > limits.max_index_bytes)
        throw std::length_error("font-cache index byte budget exceeded");
    if (bytes.size() < 12) throw std::invalid_argument("font-cache index framing is truncated");
    Reader trailer(bytes.substr(bytes.size() - 4));
    const auto directory = trailer.word();
    if (directory < 4 || directory > bytes.size() - 8)
        throw std::invalid_argument("font-cache directory offset is out of bounds");
    Reader framing(bytes.substr(directory, bytes.size() - 4 - directory));
    const auto frames = framing.word();
    if (frames > limits.max_directory_frames)
        throw std::length_error("font-cache directory frame budget exceeded");
    if (frames > framing.remaining() / 8)
        throw std::invalid_argument("font-cache directory frames exceed extent");
    std::set<std::uint32_t> positions;
    std::size_t field_count = 0;
    // Font reads use ID zero; named directory entries are validated, not followed.
    for (std::uint32_t frame = 0; frame < frames; ++frame) {
        const auto position = framing.word();
        if ((frame == 0 && position != 0) || position >= directory
            || !positions.insert(position).second)
            throw std::invalid_argument("font-cache directory frame position is invalid");
        const auto fields = framing.word();
        if (fields > limits.max_directory_fields - field_count)
            throw std::length_error("font-cache directory field budget exceeded");
        if (fields > framing.remaining() / 8)
            throw std::invalid_argument("font-cache directory fields exceed extent");
        field_count += fields;
        std::set<std::uint32_t> ids;
        for (std::uint32_t field = 0; field < fields; ++field) {
            const auto id = framing.word();
            const auto offset = framing.word();
            if (offset >= directory || !ids.insert(id).second)
                throw std::invalid_argument("font-cache directory field is invalid");
        }
    }
    if (!framing.finished())
        throw std::invalid_argument("font-cache directory has trailing bytes");
    Reader input(bytes.substr(0, directory));
    const auto count = input.word();
    if (count > limits.max_records)
        throw std::length_error("font-cache record budget exceeded");
    // Each record needs 68 bytes before its length-prefixed property bytes.
    if (count > (directory - 4) / 68)
        throw std::invalid_argument("font-cache records exceed the payload extent");
    FontCacheIndex result;
    result.records.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        FontGlyphRecord record;
        const auto size = input.word();
        if (size > limits.max_key_bytes)
            throw std::length_error("font-cache key byte budget exceeded");
        record.key.property.assign(input.take(size));
        for (auto& word : record.key.words) word = input.word();
        const auto atlas = input.word();
        if (atlas > std::uint32_t(std::numeric_limits<std::int32_t>::max()))
            throw std::invalid_argument("negative font atlas index is unsupported");
        record.atlas_index = static_cast<std::int32_t>(atlas);
        record.bearing_x = input.metric();
        record.bearing_y = input.metric();
        record.advance = input.metric();
        const auto x1 = input.metric(), y1 = input.metric();
        const auto x2 = input.metric(), y2 = input.metric();
        for (const auto coordinate : {x1, y1, x2, y2})
            if (coordinate < 0 || std::trunc(coordinate) != coordinate)
                throw std::invalid_argument("font source crop requires nonnegative integral endpoints");
        if (x2 < x1 || y2 < y1)
            throw std::invalid_argument("font source endpoints are reversed");
        record.source = {static_cast<int>(x1), static_cast<int>(y1),
                         static_cast<int>(x2 - x1 + 1), static_cast<int>(y2 - y1 + 1)};
        result.records.push_back(std::move(record));
    }
    if (!input.finished()) throw std::invalid_argument("font-cache payload has trailing bytes");
    return result;
}

Affine2D detail::validated_glyph_placement(const FontGlyph& glyph, Point pen, Color tint, Sampling sampling) {
    validate_glyph(glyph);
    validate_color(tint);
    validate_sampling(sampling);
    if (!std::isfinite(pen.x) || !std::isfinite(pen.y))
        throw std::invalid_argument("font pen must be finite");
    Affine2D transform;
    transform.tx = pen.x + glyph.bearing_x;
    transform.ty = pen.y + glyph.bearing_y;
    validate_affine(transform);
    return transform;
}
SceneNode font_glyph_node(const FontGlyph& glyph, Point pen, Color tint, Sampling sampling) {
    const auto transform = detail::validated_glyph_placement(glyph, pen, tint, sampling);
    SceneNode node;
    node.kind = SceneNodeKind::image;
    node.image = glyph.image;
    node.source = glyph.source;
    node.bounds = {0, 0, double(glyph.source.width), double(glyph.source.height)};
    node.properties.transform = transform;
    node.properties.tint = tint;
    node.sampling = sampling;
    return node;
}

FontCache::FontCache(FontCacheLimits limits) : limits_(limits) { validate_limits(limits_); }
FontRestoreResult FontCache::restore(const Resources& resources, std::string_view prefix) {
    if (restoring_) throw std::logic_error("font-cache restore cannot reenter");
    const auto index_path = resource_key(std::string(prefix) + "index.dat");
    struct RestoreGuard {
        bool& active;
        explicit RestoreGuard(bool& value) : active(value) { active = true; }
        ~RestoreGuard() { active = false; }
    } guard(restoring_);
    std::vector<std::shared_ptr<const RgbaImage>> atlases;
    std::size_t decoded_bytes = 0;
    for (std::size_t i = 0; ; ++i) {
        const auto path = resource_key(std::string(prefix) + std::to_string(i) + ".png");
        const auto bytes = resources.read(path);
        if (!bytes) break;
        if (i >= limits_.max_atlases)
            throw std::length_error("font-cache atlas budget exceeded");
        auto image = std::make_shared<RgbaImage>(decode_png_rgba(*bytes, limits_.image));
        if (image->pixels.size() > limits_.max_rgba_bytes - decoded_bytes)
            throw std::length_error("font-cache decoded pixel budget exceeded");
        decoded_bytes += image->pixels.size();
        seal_immutable_rgba(image);
        atlases.push_back(std::move(image));
    }
    const auto bytes = resources.read(index_path);
    if (!bytes) throw std::invalid_argument("font-cache index resource is missing");
    const auto index = decode_font_cache_index(*bytes, limits_);
    auto next = glyphs_;
    for (const auto& record : index.records) {
        if (std::size_t(record.atlas_index) >= atlases.size())
            throw std::invalid_argument("font glyph references a missing atlas");
        FontGlyph glyph{atlases[std::size_t(record.atlas_index)], record.bearing_x,
                        record.bearing_y, record.advance, record.source};
        validate_glyph(glyph);
        next.insert_or_assign(record.key, std::move(glyph));
    }
    const auto live = statistics(next, limits_);
    glyphs_.swap(next);
    return {index.records.size(), atlases.size(), live};
}
std::optional<FontGlyph> FontCache::find(const FontKey& key) const {
    const auto found = glyphs_.find(key);
    return found == glyphs_.end() ? std::nullopt : std::optional<FontGlyph>(found->second);
}
FontCacheStats FontCache::stats() const { return statistics(glyphs_, limits_); }
void FontCache::clear() {
    if (restoring_) throw std::logic_error("font-cache clear during restore is unsupported");
    glyphs_.clear();
}
} // namespace selenis
