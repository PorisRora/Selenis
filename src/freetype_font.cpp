// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/freetype_font.hpp"
#include "selenis/font_state.hpp"
#include "selenis/portable_font.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <cmath>
#include <limits>
#include <map>
#include <tuple>
#include <utility>
#include <vector>
#if defined(SELENIS_FREETYPE) && SELENIS_FREETYPE
#include "sha1.hpp"
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_SYNTHESIS_H
#endif

namespace selenis {
namespace {
using Error = FreeTypeFontErrorCode;
#if defined(SELENIS_FREETYPE) && SELENIS_FREETYPE
std::string font_sha1(std::string_view bytes) {
    std::uint32_t digest[5];
    std::uint64_t transforms;
    std::string buffer;
    reset(digest, buffer, transforms);
    const auto hash_block = [&](const unsigned char* data) {
        std::uint32_t words[BLOCK_INTS];
        for (std::size_t index = 0; index < BLOCK_INTS; ++index) {
            const auto* word = data + 4 * index;
            words[index] = (std::uint32_t(word[0]) << 24) | (std::uint32_t(word[1]) << 16)
                         | (std::uint32_t(word[2]) << 8) | std::uint32_t(word[3]);
        }
        transform(digest, words, transforms);
    };
    while (bytes.size() >= BLOCK_BYTES) {
        hash_block(reinterpret_cast<const unsigned char*>(bytes.data()));
        bytes.remove_prefix(BLOCK_BYTES);
    }
    const auto total_bits = (transforms * BLOCK_BYTES + bytes.size()) * 8;
    std::array<unsigned char, 2 * BLOCK_BYTES> final_blocks{};
    if (!bytes.empty()) std::memcpy(final_blocks.data(), bytes.data(), bytes.size());
    final_blocks[bytes.size()] = 0x80;
    const auto final_size = bytes.size() < BLOCK_BYTES - 8 ? BLOCK_BYTES : 2 * BLOCK_BYTES;
    for (unsigned index = 0; index < 8; ++index)
        final_blocks[final_size - 1 - index] = static_cast<unsigned char>(total_bits >> (8 * index));
    hash_block(final_blocks.data());
    if (final_size == 2 * BLOCK_BYTES) hash_block(final_blocks.data() + BLOCK_BYTES);
    constexpr std::string_view hex = "0123456789abcdef";
    std::string result(40, '0');
    for (std::size_t word = 0; word < 5; ++word)
        for (unsigned digit = 0; digit < 8; ++digit)
            result[word * 8 + digit] = hex[(digest[word] >> (28 - 4 * digit)) & 0xF];
    return result;
}
#endif
[[noreturn]] void fail(Error code, const char* message, int native_error = 0) {
    throw FreeTypeFontError(code, message, native_error);
}
void validate_limits(const FreeTypeFontOptions& options) {
    const auto& l = options.limits;
    if (!l.max_font_bytes || l.max_font_bytes > 32 * 1024 * 1024
        || !l.max_total_font_bytes || l.max_total_font_bytes > 128 * 1024 * 1024
        || !l.max_faces || l.max_faces > 64
        || !l.max_cached_glyphs || l.max_cached_glyphs > 16384
        || !l.max_cached_rgba_bytes || l.max_cached_rgba_bytes > 128 * 1024 * 1024
        || !l.max_glyph_rgba_bytes || l.max_glyph_rgba_bytes > 16 * 1024 * 1024
        || !l.max_glyph_dimension || l.max_glyph_dimension > 2048
        || !l.max_size || l.max_size > 512 || options.face_index > 65535)
        fail(Error::invalid_request, "FreeType budgets/face index exceed project bounds");
    if (options.profile != FreeTypeFontProfile::observedCellNoHinting
        && options.profile != FreeTypeFontProfile::PixelDefault)
        fail(Error::invalid_request, "unknown FreeType font profile");
    if (options.missing_glyph_policy != FreeTypeMissingGlyphPolicy::Reject
        && options.missing_glyph_policy != FreeTypeMissingGlyphPolicy::FaceNotdef)
        fail(Error::invalid_request, "unknown FreeType missing-glyph policy");
}
#if defined(SELENIS_FREETYPE) && SELENIS_FREETYPE
void validate_style(const FontStyle& style, const FreeTypeFontLimits& limits, bool allow_empty_face = false) {
    if ((!allow_empty_face && style.face.empty()) || style.face.size() > 1024 || !style.size || style.size > limits.max_size)
        fail(Error::invalid_request, "FreeType face/size invalid");
    for (unsigned char c : style.face)
        if (c < 32 || c == 127) fail(Error::invalid_request, "FreeType face contains a control byte");
    if (style.shadow > 64 || style.outline > 64 || (style.flags & ~3u))
        fail(Error::unsupported_style, "FreeType requires ordinary shadow/outline <= 64 and bold/italic flags only");
    if (style.color > 0xffffff || style.shadow_color > 0xffffff || style.outline_color > 0xffffff)
        fail(Error::invalid_request, "FreeType color is outside RGB24");
}
bool whitespace(char32_t code) {
    return code == 0x20 || code == 0xa0 || code == 0x1680
        || (code >= 0x2000 && code <= 0x200a) || code == 0x202f
        || code == 0x205f || code == 0x3000;
}
void validate_code(char32_t code) {
    if (code > 0x10ffff || (code >= 0xd800 && code <= 0xdfff)
        || code < 32 || (code >= 0x7f && code <= 0x9f))
        fail(Error::invalid_request, "FreeType requires a printable Unicode scalar; layout handles LF");
}
struct BusyGuard {
    bool& busy;
    explicit BusyGuard(bool& b) : busy(b) {
        if (busy) fail(Error::reentrant_access, "FreeType resource rasterizer cannot reenter");
        busy = true;
    }
    ~BusyGuard() { busy = false; }
};
#endif
std::size_t bitmap_extent(const FreeTypeBitmapView& b, ImageLimits limits) {
    if (!limits.max_dimension || !limits.max_rgba_bytes || !b.width || !b.rows || !b.pitch)
        fail(Error::invalid_request, "FreeType bitmap extent/pitch must be nonzero");
    if (b.width > limits.max_dimension || b.rows > limits.max_dimension
        || std::uint64_t(b.width) * b.rows > limits.max_rgba_bytes / 4)
        fail(Error::budget_exceeded, "FreeType bitmap dimensions/RGBA budget exceeded");
    const auto pitch = std::int64_t(b.pitch);
    const auto stride = std::uint64_t(pitch < 0 ? -pitch : pitch);
    std::uint64_t row_bytes;
    switch (b.mode) {
    case FreeTypeBitmapMode::grayscale:
        if (b.num_grays < 2 || b.num_grays > 256)
            fail(Error::invalid_request, "FreeType grayscale level count invalid");
        row_bytes = b.width;
        break;
    case FreeTypeBitmapMode::mono: row_bytes = (std::uint64_t(b.width) + 7) / 8; break;
    default: fail(Error::unsupported_font, "FreeType bitmap format unsupported");
    }
    if (stride < row_bytes)
        fail(Error::invalid_request, "FreeType bitmap pitch is smaller than a row");
    const auto extent = stride * (b.rows - 1) + row_bytes;
    if (extent > b.bytes.size() || extent > std::uint64_t(std::numeric_limits<std::ptrdiff_t>::max()))
        fail(Error::invalid_request, "FreeType bitmap row extent exceeds owned bytes");
    return static_cast<std::size_t>(stride);
}
} // namespace

FreeTypeFontError::FreeTypeFontError(Error code, std::string message, int native_error)
    : std::runtime_error(std::move(message)), code_(code), native_error_(native_error) {}

RgbaImage freetype_bitmap_rgba(const FreeTypeBitmapView& bitmap, std::uint32_t color, ImageLimits limits) {
    if (color > 0xffffff) fail(Error::invalid_request, "FreeType bitmap color is outside RGB24");
    const auto stride = bitmap_extent(bitmap, limits);
    RgbaImage result;
    result.width = bitmap.width; result.height = bitmap.rows;
    result.pixels.resize(std::size_t(bitmap.width) * bitmap.rows * 4);
    for (unsigned y = 0; y < bitmap.rows; ++y) {
        const auto physical_y = bitmap.pitch < 0 ? bitmap.rows - 1 - y : y;
        const auto* row = reinterpret_cast<const unsigned char*>(bitmap.bytes.data()) + physical_y * stride;
        for (unsigned x = 0; x < bitmap.width; ++x) {
            unsigned alpha;
            if (bitmap.mode == FreeTypeBitmapMode::mono) alpha = (row[x / 8] & (128u >> (x % 8))) ? 255 : 0;
            else {
                if (row[x] >= bitmap.num_grays)
                    fail(Error::invalid_request, "FreeType grayscale sample exceeds declared levels");
                alpha = (unsigned(row[x]) * 255 + (bitmap.num_grays - 1) / 2) / (bitmap.num_grays - 1);
            }
            const auto at = (std::size_t(y) * bitmap.width + x) * 4;
            result.pixels[at] = static_cast<unsigned char>(color >> 16);
            result.pixels[at + 1] = static_cast<unsigned char>(color >> 8);
            result.pixels[at + 2] = static_cast<unsigned char>(color);
            result.pixels[at + 3] = static_cast<unsigned char>(alpha);
        }
    }
    return result;
}

bool freetype_font_available() noexcept {
#if defined(SELENIS_FREETYPE) && SELENIS_FREETYPE
    return true;
#else
    return false;
#endif
}

#if defined(SELENIS_FREETYPE) && SELENIS_FREETYPE
struct FreeTypeFont::Impl {
    struct Library {
        FT_Library native = nullptr;
        Library() {
            const auto error = FT_Init_FreeType(&native);
            if (error) fail(Error::rasterization_failed, "FreeType initialization failed", error);
        }
        ~Library() { if (native) FT_Done_FreeType(native); }
    };
    struct Face {
        std::shared_ptr<Library> library;
        std::string bytes;
        std::string sha1;
        FT_Face native = nullptr;
        std::uint64_t identity = 0, touched = 0;
        const std::string& portable_sha1() {
            if (sha1.empty()) sha1 = font_sha1(bytes);
            return sha1;
        }
        ~Face() { if (native) FT_Done_Face(native); }
    };
    using Key = std::tuple<std::uint64_t, unsigned, FreeTypeFontProfile, FreeTypeMissingGlyphPolicy, unsigned, unsigned,
        char32_t, unsigned, unsigned, std::uint32_t, std::uint32_t, std::uint32_t>;
    struct CachedGlyph { FontLayoutGlyph value; std::uint64_t touched; };
    std::shared_ptr<Library> library;
    ResourceReader reader;
    ResourceIdentity resource_identity;
    struct SourceFace {
        std::weak_ptr<const void> owner;
        std::string key;
        std::weak_ptr<Face> face;
    };
    std::vector<SourceFace> source_faces;
    FreeTypeFontOptions options;
    std::string library_version, identity;
    std::vector<std::shared_ptr<Face>> faces;
    std::map<Key, CachedGlyph> glyphs;
    std::size_t font_bytes = 0, rgba_bytes = 0;
    std::uint64_t next_identity = 0, clock = 0;
    bool busy = false;

    Impl(ResourceReader input, FreeTypeFontOptions configuration, ResourceIdentity identity_query)
        : reader(std::move(input)), resource_identity(std::move(identity_query)), options(configuration) {
        validate_limits(options);
        if (!reader) fail(Error::invalid_request, "FreeType resource reader required");
        library = std::make_shared<Library>();
        {
            int major, minor, patch;
            FT_Library_Version(library->native, &major, &minor, &patch);
            library_version = std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch);
            identity = options.profile == FreeTypeFontProfile::observedCellNoHinting
                ? "arb.ft/cell-load6-post-bold-oblique-floor26.6-cell-origin/ordinary-bounds64/v2"
                : "arb.ft/pixel-default-post-bold-oblique-floor26.6-cell-origin/ordinary-bounds64/v2";
            if (options.missing_glyph_policy == FreeTypeMissingGlyphPolicy::FaceNotdef)
                identity += ";missing=face-notdef";
            identity += ";ft=" + library_version;
        }
    }
    std::uint64_t tick() {
        if (clock == std::numeric_limits<std::uint64_t>::max())
            fail(Error::budget_exceeded, "FreeType cache usage counter exhausted");
        return ++clock;
    }
    void erase_glyph(std::map<Key, CachedGlyph>::iterator i) noexcept {
        if (i->second.value.glyph.image) rgba_bytes -= i->second.value.glyph.image->pixels.size();
        glyphs.erase(i);
    }
    FreeTypeFontStats statistics() const noexcept {
        FreeTypeFontStats result{faces.size(), font_bytes, glyphs.size(), rgba_bytes};
        for (const auto& face : faces) {
            if (face.use_count() == 1) continue;
            ++result.selected_faces;
            result.selected_font_bytes += face->bytes.size();
        }
        return result;
    }
    [[noreturn]] void face_budget_exceeded(std::string_view reason, const FontStyle& style,
                                         std::size_t requested_bytes) const {
        const auto current = statistics();
        const auto& limits = options.limits;
        throw FreeTypeFontError(Error::budget_exceeded, std::string(reason)
            + "; face=" + style.face + "; request_bytes=" + std::to_string(requested_bytes)
            + "; font_bytes=" + std::to_string(current.font_bytes) + "/" + std::to_string(limits.max_total_font_bytes)
            + "; faces=" + std::to_string(current.faces) + "/" + std::to_string(limits.max_faces)
            + "; selected_faces=" + std::to_string(current.selected_faces)
            + "; selected_font_bytes=" + std::to_string(current.selected_font_bytes)
            + "; max_font_bytes=" + std::to_string(limits.max_font_bytes));
    }
    void evict_face(const FontStyle& style, std::size_t requested_bytes) {
        auto victim = faces.end();
        for (auto i = faces.begin(); i != faces.end(); ++i)
            if (i->use_count() == 1 && (victim == faces.end() || (*i)->touched < (*victim)->touched)) victim = i;
        if (victim == faces.end())
            face_budget_exceeded("FreeType active selections exhaust face/cache budget", style, requested_bytes);
        const auto id = (*victim)->identity;
        for (auto i = glyphs.begin(); i != glyphs.end();) {
            auto current = i++;
            if (std::get<0>(current->first) == id) erase_glyph(current);
        }
        font_bytes -= (*victim)->bytes.size();
        faces.erase(victim);
    }
    std::shared_ptr<Face> read_face(const FontStyle& style) {
        auto identity = resource_identity ? resource_identity(style.face) : std::nullopt;
        if (identity && (!identity->owner || identity->key.empty() || identity->key.size() > 1024))
            fail(Error::invalid_request, "immutable font resource identity is invalid");
        if (identity) for (const auto& source : source_faces)
            if (source.key == identity->key && source.owner.lock() == identity->owner)
                if (auto face = source.face.lock()) { face->touched = tick(); return face; }
        std::optional<std::string> bytes;
        try { bytes = reader(style.face); }
        catch (const std::bad_alloc&) { throw; }
        catch (const FreeTypeFontError& e) {
            if (e.code() == Error::reentrant_access) throw;
            throw FreeTypeFontError(Error::resource_failure, "FreeType resource reader failed: " + std::string(e.what()));
        }
        catch (const std::exception& e) {
            throw FreeTypeFontError(Error::resource_failure, "FreeType resource reader failed: " + std::string(e.what()));
        }
        catch (...) { fail(Error::resource_failure, "FreeType resource reader failed"); }
        if (!bytes) fail(Error::missing_resource, "FreeType font resource missing");
        auto face = owned_face(std::move(*bytes), style);
        if (identity) {
            // Weak leases never extend face/provider residency. Bound source
            // aliases by the existing face count, including alternate paths.
            source_faces.erase(std::remove_if(source_faces.begin(),source_faces.end(),
                [](const SourceFace& source) { return source.owner.expired() || source.face.expired(); }),source_faces.end());
            SourceFace source{identity->owner,std::move(identity->key),face};
            if (source_faces.size() < options.limits.max_faces) source_faces.push_back(std::move(source));
            else source_faces.front() = std::move(source);
        }
        return face;
    }
    std::shared_ptr<Face> owned_face(std::string bytes, const FontStyle& style) {
        if (bytes.empty()) fail(Error::invalid_font, "FreeType font resource is empty");
        const auto& limits = options.limits;
        if (bytes.size() > limits.max_font_bytes || bytes.size() > limits.max_total_font_bytes)
            face_budget_exceeded("FreeType font resource byte budget exceeded", style, bytes.size());
        for (auto& face : faces) {
            if (face->bytes == bytes) { face->touched = tick(); return face; }
        }
        if (next_identity == std::numeric_limits<std::uint64_t>::max())
            fail(Error::budget_exceeded, "FreeType content identities exhausted");
        auto candidate = std::make_shared<Face>();
        candidate->library = library;
        candidate->bytes = std::move(bytes);
        const auto error = FT_New_Memory_Face(library->native,
            reinterpret_cast<const FT_Byte*>(candidate->bytes.data()),
            static_cast<FT_Long>(candidate->bytes.size()), static_cast<FT_Long>(options.face_index), &candidate->native);
        if (error) fail(Error::invalid_font, "FreeType rejected font bytes/face index", error);
        if (!FT_IS_SCALABLE(candidate->native) || !candidate->native->units_per_EM)
            fail(Error::unsupported_font, "FreeType backend requires a scalable font with EM metrics");
        const auto charmap_error = FT_Select_Charmap(candidate->native, FT_ENCODING_UNICODE);
        if (charmap_error) fail(Error::unsupported_font, "FreeType font has no Unicode charmap", charmap_error);
        const auto selected = statistics();
        if (selected.selected_faces >= limits.max_faces
            || candidate->bytes.size() > limits.max_total_font_bytes - selected.selected_font_bytes)
            face_budget_exceeded("FreeType active selections exhaust face/cache budget", style, candidate->bytes.size());
        candidate->touched = tick();
        candidate->identity = ++next_identity;
        // Allocation before eviction keeps a failed vector growth from retiring valid cache entries.
        faces.reserve(std::min(limits.max_faces + 1, faces.size() + 1));
        while (faces.size() >= limits.max_faces || candidate->bytes.size() > limits.max_total_font_bytes - font_bytes)
            evict_face(style, candidate->bytes.size());
        font_bytes += candidate->bytes.size();
        faces.push_back(std::move(candidate));
        return faces.back();
    }
    FreeTypeFontMetrics resize(Face& face, const FontStyle& style) {
        FT_Error error;
        if (options.profile == FreeTypeFontProfile::observedCellNoHinting) {
            FT_Size_RequestRec request{};
            request.type = FT_SIZE_REQUEST_TYPE_CELL;
            request.height = static_cast<FT_Long>(style.size) * 64;
            error = FT_Request_Size(face.native, &request);
        } else error = FT_Set_Pixel_Sizes(face.native, 0, style.size);
        if (error) fail(Error::rasterization_failed, "FreeType size request failed", error);
        const auto* f = face.native;
        const auto cell = std::int64_t(f->size->metrics.y_ppem) * f->ascender / f->units_per_EM;
        const auto height = options.profile == FreeTypeFontProfile::observedCellNoHinting
            ? double(style.size) : std::ceil(double(f->size->metrics.y_ppem)
                * (int(f->ascender) - int(f->descender)) / f->units_per_EM);
        if (std::abs(cell) > 1000000 || !std::isfinite(height) || height <= 0 || height > 1000000)
            fail(Error::unsupported_font, "FreeType cell metrics out of bounds");
        return {face.identity, options.face_index, f->units_per_EM,
            f->size->metrics.x_ppem, f->size->metrics.y_ppem, f->ascender, f->descender,
            double(cell), height, 0, std::uint32_t(options.profile == FreeTypeFontProfile::observedCellNoHinting
                ? FT_LOAD_NO_HINTING | FT_LOAD_RENDER : FT_LOAD_DEFAULT | FT_LOAD_RENDER)};
    }
    FontLayoutGlyph rasterize(Face& face, char32_t code, const FontStyle& style) {
        const auto metrics = resize(face, style);
        const auto index = FT_Get_Char_Index(face.native, static_cast<FT_ULong>(code));
        if (!index && options.missing_glyph_policy == FreeTypeMissingGlyphPolicy::Reject)
            fail(Error::missing_glyph, "FreeType font has no requested Unicode glyph");
        // FT_Load_Char maps through this charmap then loads the resulting index,
        // including 0. Keep the selected face and check the actual load result.
        const auto error = FT_Load_Glyph(face.native, index, static_cast<FT_Int32>(metrics.load_flags));
        if (error) fail(Error::rasterization_failed, "FreeType glyph load/render failed", error);
        auto* slot = face.native->glyph;
        if (style.flags & 1) FT_GlyphSlot_Embolden(slot);
        // Reference order is after FT_LOAD_RENDER. On upstream 2.13.2 this
        // outline-only operation does not slant an already rendered bitmap.
        if (style.flags & 2) FT_GlyphSlot_Oblique(slot);
        const auto fixed_advance = std::int64_t(slot->advance.x);
        const auto advance = fixed_advance / 64 - (fixed_advance < 0 && fixed_advance % 64 ? 1 : 0);
        const double bearing_y = metrics.cell_ascender - double(slot->bitmap_top);
        if (advance < 0) fail(Error::unsupported_font, "FreeType negative advance is unsupported by plain horizontal layout");
        if (advance > 1000000 || std::abs(std::int64_t(slot->bitmap_left)) > 1000000 || std::abs(bearing_y) > 1000000)
            fail(Error::unsupported_font, "FreeType glyph metrics out of bounds");
        const auto extra = std::uint64_t(style.shadow) + 2 * std::uint64_t(style.outline);
        const auto expanded_advance = std::uint64_t(advance) + extra;
        if (expanded_advance > std::numeric_limits<std::uint32_t>::max())
            fail(Error::unsupported_font, "FreeType expanded advance exceeds ordinary unsigned metrics");
        // The ordinary surface exposes binary32 metrics; do not subtract the
        // outline inset from the bearings when placing the expanded image.
        const auto surface_advance = double(float(static_cast<std::uint32_t>(expanded_advance)));
        const auto surface_bearing_x = double(float(slot->bitmap_left));
        const auto surface_bearing_y = double(float(bearing_y));
        const auto blank = [&]() -> FontLayoutGlyph {
            if (!whitespace(code) || advance <= 0)
                fail(Error::unsupported_font, "FreeType empty glyph is not advancing whitespace");
            return {{nullptr, surface_bearing_x, surface_bearing_y, surface_advance, {}}, true, metrics.cell_height, true};
        };
        const auto& bitmap = slot->bitmap;
        if (!bitmap.width || !bitmap.rows) return blank();
        if (slot->format != FT_GLYPH_FORMAT_BITMAP || !bitmap.buffer)
            fail(Error::unsupported_font, "FreeType glyph is not an owned bitmap");
        FreeTypeBitmapMode mode;
        if (bitmap.pixel_mode == FT_PIXEL_MODE_GRAY) mode = FreeTypeBitmapMode::grayscale;
        else if (bitmap.pixel_mode == FT_PIXEL_MODE_MONO) mode = FreeTypeBitmapMode::mono;
        else fail(Error::unsupported_font, "FreeType only supports grayscale/mono bitmaps");
        const bool decorated = style.shadow || style.outline;
        if (decorated && (mode != FreeTypeBitmapMode::grayscale || bitmap.num_grays != 256))
            fail(Error::unsupported_font, "FreeType ordinary decorations require 256-level grayscale");
        // FreeType owns this slot buffer, but its negative-pitch allocation
        // base has not been established for rendered load + synthesis. Refuse
        // it before forming a span. Explicit backed low-address bitmap views
        // keep their documented negative-pitch conversion independently.
        if (bitmap.pitch < 0)
            fail(Error::unsupported_font, "FreeType negative-pitch slot allocation convention is unverified");
        const auto pitch = std::int64_t(bitmap.pitch);
        const auto stride = std::uint64_t(pitch);
        const auto& limits = options.limits;
        // Validate before forming a view of FreeType's buffer or walking its rows.
        if (!stride || bitmap.width > limits.max_glyph_dimension || bitmap.rows > limits.max_glyph_dimension
            || std::uint64_t(bitmap.width) * bitmap.rows > limits.max_glyph_rgba_bytes / 4
            || stride * bitmap.rows > 16 * 1024 * 1024)
            fail(Error::budget_exceeded, "FreeType rendered bitmap budget exceeded");
        ImageLimits image_limits;
        image_limits.max_dimension = limits.max_glyph_dimension;
        image_limits.max_rgba_bytes = limits.max_glyph_rgba_bytes;
        const FreeTypeBitmapView view{
            std::string_view(reinterpret_cast<const char*>(bitmap.buffer), static_cast<std::size_t>(stride * bitmap.rows)),
            bitmap.width, bitmap.rows, bitmap.pitch, mode, bitmap.num_grays};
        const auto checked_stride = bitmap_extent(view, image_limits);
        bool ink = false;
        for (unsigned y = 0; y < bitmap.rows; ++y) {
            const auto* row = bitmap.buffer + std::size_t(y) * checked_stride;
            for (unsigned x = 0; x < bitmap.width; ++x) {
                if (mode == FreeTypeBitmapMode::mono) ink |= (row[x / 8] & (128u >> (x % 8))) != 0;
                else {
                    if (row[x] >= bitmap.num_grays)
                        fail(Error::invalid_request, "FreeType grayscale sample exceeds declared levels");
                    ink |= row[x] != 0;
                }
            }
        }
        if (!ink) return blank();
        const auto expanded_width = std::uint64_t(bitmap.width) + extra;
        const auto expanded_height = std::uint64_t(bitmap.rows) + extra;
        if (expanded_width > limits.max_glyph_dimension || expanded_height > limits.max_glyph_dimension
            || expanded_width > std::uint64_t(std::numeric_limits<int>::max())
            || expanded_height > std::uint64_t(std::numeric_limits<int>::max())
            || expanded_width * expanded_height > limits.max_glyph_rgba_bytes / 4)
            fail(Error::budget_exceeded, "FreeType expanded glyph dimensions/RGBA budget exceeded");
        auto image = seal_immutable_rgba(std::make_shared<const RgbaImage>(decorated
            ? freetype_bitmap_rgba(view, style, image_limits)
            : freetype_bitmap_rgba(view, style.color, image_limits)));
        return {{std::move(image), surface_bearing_x, surface_bearing_y, surface_advance,
            {0, 0, int(expanded_width), int(expanded_height)}}, false, metrics.cell_height, true};
    }
    FontLayoutGlyph resolve(char32_t code, const FontStyle& input) {
        BusyGuard guard(busy);
        validate_code(code); validate_style(input, options.limits);
        const FontStyle style = input; // Reader callbacks cannot change this request's validated properties.
        auto face = read_face(style);
        return resolve_face(code, style, *face);
    }
    FontLayoutGlyph resolve_face(char32_t code, const FontStyle& style, Face& face) {
        const Key key{face.identity, options.face_index, options.profile, options.missing_glyph_policy, style.size, style.flags, code,
            style.shadow, style.outline, style.color, style.shadow_color, style.outline_color};
        const auto found = glyphs.find(key);
        if (found != glyphs.end()) { found->second.touched = tick(); return found->second.value; }
        auto value = rasterize(face, code, style);
        const auto bytes = value.glyph.image ? value.glyph.image->pixels.size() : 0;
        if (bytes > options.limits.max_cached_rgba_bytes)
            fail(Error::budget_exceeded, "FreeType single glyph exceeds cache RGBA budget");
        // Allocate the new entry before retiring any previous memoized glyph.
        glyphs.emplace(key, CachedGlyph{value, tick()});
        while (glyphs.size() > options.limits.max_cached_glyphs
            || bytes > options.limits.max_cached_rgba_bytes - rgba_bytes) {
            auto victim = glyphs.end();
            for (auto i = glyphs.begin(); i != glyphs.end(); ++i)
                if (i->first != key && (victim == glyphs.end() || i->second.touched < victim->second.touched)) victim = i;
            if (victim == glyphs.end()) fail(Error::budget_exceeded, "FreeType cache cannot evict a glyph");
            erase_glyph(victim);
        }
        rgba_bytes += bytes;
        return value;
    }
};
#else
struct FreeTypeFont::Impl {
    FreeTypeFontOptions options;
    Impl(ResourceReader reader, FreeTypeFontOptions configuration, ResourceIdentity) : options(configuration) {
        validate_limits(options);
        if (!reader) fail(Error::invalid_request, "FreeType resource reader required");
        fail(Error::backend_unavailable, "FreeType backend was not compiled (SELENIS_FREETYPE=OFF)");
    }
};
#endif

FreeTypeFont::FreeTypeFont(ResourceReader reader, FreeTypeFontOptions options, ResourceIdentity identity)
    : impl_(std::make_unique<Impl>(std::move(reader), options, std::move(identity))) {}
FreeTypeFont::~FreeTypeFont() = default;
FontLayoutGlyph FreeTypeFont::resolve(char32_t code, const FontStyle& style) {
#if defined(SELENIS_FREETYPE) && SELENIS_FREETYPE
    return impl_->resolve(code, style);
#else
    (void)code; (void)style;
    fail(Error::backend_unavailable, "FreeType backend was not compiled");
#endif
}
void FreeTypeFont::select_for_print(const FontStyle& style, FontBackendSelection& selection) {
#if defined(SELENIS_FREETYPE) && SELENIS_FREETYPE
    BusyGuard guard(impl_->busy);
    validate_style(style, impl_->options.limits, true);
    const FontStyle request = style;
    if (selection.library_ && selection.library_ != impl_->library)
        fail(Error::invalid_request, "FreeType selection belongs to another rasterizer");
    auto next = selection;
    next.snapshot_.requested_face = request.face;
    next.snapshot_.requested_size = request.size;
    next.snapshot_.resource_missing = request.face.empty();
    next.requested_flags_ = request.flags;
    std::shared_ptr<Impl::Face> face;
    try { if (!request.face.empty()) face = impl_->read_face(request); }
    catch (const FreeTypeFontError& error) {
        if (error.code() != Error::missing_resource) throw;
        next.snapshot_.resource_missing = true;
    }
    if (face) {
        next.face_ = face;
        next.snapshot_.active_face = request.face;
        next.snapshot_.active_identity = face->identity;
        next.active_size_ = request.size;
        next.active_flags_ = request.flags;
    }
    next.library_ = impl_->library;
    selection = std::move(next);
#else
    (void)style; (void)selection;
    fail(Error::backend_unavailable, "FreeType backend was not compiled");
#endif
}
bool FreeTypeFont::begin_block(const FontStyle& style, FontBackendSelection& selection) {
#if defined(SELENIS_FREETYPE) && SELENIS_FREETYPE
    const FontStyle request = style;
    {
        BusyGuard guard(impl_->busy);
        validate_style(request, impl_->options.limits, true);
        if (selection.library_ && selection.library_ != impl_->library)
            fail(Error::invalid_request, "FreeType selection belongs to another rasterizer");
        if (selection.library_) {
            if (!selection.requested_flags_)
                fail(Error::invalid_request, "FreeType block selection lacks restored Init flags");
            if (selection.snapshot_.requested_face == request.face
                && selection.snapshot_.requested_size == request.size
                && *selection.requested_flags_ == request.flags)
                return true;
        }
    }
    select_for_print(request, selection);
    return !selection.snapshot_.resource_missing;
#else
    (void)style; (void)selection;
    fail(Error::backend_unavailable, "FreeType backend was not compiled");
#endif
}
FontLayoutGlyph FreeTypeFont::resolve_selected(char32_t code, const FontStyle& style,
                                               const FontBackendSelection& selection,
                                               const FontCache* imported_cache) {
#if defined(SELENIS_FREETYPE) && SELENIS_FREETYPE
    BusyGuard guard(impl_->busy);
    validate_code(code); validate_style(style, impl_->options.limits, true);
    const FontStyle request = style;
    if (selection.library_ != impl_->library || selection.snapshot_.requested_face != request.face
        || selection.snapshot_.requested_size != request.size
        || (selection.requested_flags_ && *selection.requested_flags_ != request.flags))
        fail(Error::invalid_request, "FreeType print selection is foreign or does not match request");
    if (!selection.face_) {
        if (!selection.snapshot_.resource_missing)
            fail(Error::invalid_request, "FreeType print has no selected backend");
        return {{nullptr, 0, 0, 0, {}}, false, double(request.size), true, true};
    }
    if (!selection.active_size_ || !selection.active_flags_)
        fail(Error::invalid_request, "FreeType selected backend lacks restored Init attributes");
    if (imported_cache) {
        if (impl_->options.profile != FreeTypeFontProfile::observedCellNoHinting)
            fail(Error::unsupported_style, "imported native font cache requires the observed cell profile");
        if (const auto cached = imported_cache->find(font_cache_key(request, code)))
            return {*cached, false, double(request.size), true};
    }
    auto face = std::static_pointer_cast<Impl::Face>(selection.face_);
    face->touched = impl_->tick();
    // Renderer colors/decorations and imported-cache keys use the request;
    // FreeType retains size and synthesis flags from its last successful Init.
    auto raster_style = request;
    raster_style.size = *selection.active_size_;
    raster_style.flags = *selection.active_flags_;
    auto result = impl_->resolve_face(code, raster_style, *face);
    if (impl_->options.profile == FreeTypeFontProfile::observedCellNoHinting)
        result.cell_height = double(request.size);
    return result;
#else
    (void)code; (void)style; (void)selection; (void)imported_cache;
    fail(Error::backend_unavailable, "FreeType backend was not compiled");
#endif
}
bool FreeTypeFont::has_selected_backend(const FontBackendSelection& selection) const noexcept {
#if defined(SELENIS_FREETYPE) && SELENIS_FREETYPE
    return selection.library_ == impl_->library;
#else
    (void)selection; return false;
#endif
}
FreeTypeFontMetrics FreeTypeFont::metrics(const FontStyle& style) {
#if defined(SELENIS_FREETYPE) && SELENIS_FREETYPE
    BusyGuard guard(impl_->busy);
    validate_style(style, impl_->options.limits);
    const FontStyle request = style;
    auto face = impl_->read_face(request);
    return impl_->resize(*face, request);
#else
    (void)style;
    fail(Error::backend_unavailable, "FreeType backend was not compiled");
#endif
}
std::string FreeTypeFont::version() const {
#if defined(SELENIS_FREETYPE) && SELENIS_FREETYPE
    return impl_->library_version;
#else
    return {};
#endif
}
std::string_view FreeTypeFont::profile_identity() const noexcept {
#if defined(SELENIS_FREETYPE) && SELENIS_FREETYPE
    return impl_->identity;
#else
    return "arb.ft/unavailable";
#endif
}
FreeTypeFontProfile FreeTypeFont::profile() const noexcept { return impl_->options.profile; }
FreeTypeMissingGlyphPolicy FreeTypeFont::missing_glyph_policy() const noexcept {
    return impl_->options.missing_glyph_policy;
}
FreeTypeFontStats FreeTypeFont::stats() const noexcept {
#if defined(SELENIS_FREETYPE) && SELENIS_FREETYPE
    return impl_->statistics();
#else
    return {};
#endif
}
void FreeTypeFont::clear_cache() {
#if defined(SELENIS_FREETYPE) && SELENIS_FREETYPE
    BusyGuard guard(impl_->busy);
    impl_->glyphs.clear(); impl_->rgba_bytes = 0;
    impl_->source_faces.clear();
    for (auto i = impl_->faces.begin(); i != impl_->faces.end();) {
        if (i->use_count() != 1) { ++i; continue; }
        impl_->font_bytes -= (*i)->bytes.size();
        i = impl_->faces.erase(i);
    }
#endif
}
PortableFontArchive FreeTypeFont::portable_archive_identity() const {
#if defined(SELENIS_FREETYPE) && SELENIS_FREETYPE
    if (impl_->busy) fail(Error::reentrant_access, "portable font identity during rasterizer mutation");
    PortableFontArchive result; result.backend_identity = impl_->identity; result.face_index = impl_->options.face_index;
    return result;
#else
    fail(Error::backend_unavailable, "FreeType backend was not compiled");
#endif
}
PortableFontSelection FreeTypeFont::export_portable_selection(
        const FontBackendSelection& selection, PortableFontArchive& archive) const {
#if defined(SELENIS_FREETYPE) && SELENIS_FREETYPE
    if (impl_->busy || selection.library_ != impl_->library)
        fail(Error::invalid_request, "portable font capture requires the actual idle rasterizer owner");
    (void)portable_font_archive_bytes(archive);
    if (!archive.backend_identity.empty() && (archive.backend_identity != impl_->identity
        || archive.face_index != impl_->options.face_index))
        fail(Error::invalid_request, "portable font archive mixes rasterizer identities");
    const auto& snapshot = selection.snapshot_;
    if (!selection.requested_flags_ || (selection.face_ && (!selection.active_size_ || !selection.active_flags_)))
        fail(Error::invalid_request, "portable font selection lacks Init attributes");
    PortableFontSelection result{snapshot.requested_face, snapshot.active_face, snapshot.requested_size,
                                0, snapshot.resource_missing, *selection.requested_flags_,
                                selection.active_size_.value_or(0), selection.active_flags_.value_or(0)};
    std::optional<PortableFontFace> incoming;
    if (selection.face_) {
        const auto face = std::static_pointer_cast<Impl::Face>(selection.face_);
        if (face->library != impl_->library || face->identity != snapshot.active_identity)
            fail(Error::invalid_request, "portable font selection identity differs from its owned face");
        const auto& content_sha1 = face->portable_sha1();
        for (const auto& item : archive.faces) if (item.encoded_sha1 == content_sha1) { result.active_font = item.id; break; }
        if (!result.active_font) {
            std::size_t bytes = 0; for (const auto& item : archive.faces) bytes += static_cast<std::size_t>(item.encoded_bytes);
            if (archive.faces.size() == 64 || face->bytes.size() > 128 * 1024 * 1024 - bytes)
                fail(Error::budget_exceeded, "portable font archive exceeds face/encoded-byte limits");
            result.active_font = static_cast<std::uint32_t>(archive.faces.size() + 1);
            incoming = PortableFontFace{result.active_font, snapshot.active_face, face->bytes.size(), content_sha1};
        }
    } else if (snapshot.active_identity) fail(Error::invalid_request, "portable cold font has an active identity");
    auto identity = impl_->identity;
    // All copies and growth precede the nonthrowing logical publication.
    if (incoming) archive.faces.reserve(archive.faces.size() + 1);
    if (incoming) archive.faces.push_back(std::move(*incoming));
    archive.backend_identity.swap(identity); archive.face_index = impl_->options.face_index;
    return result;
#else
    (void)selection; (void)archive;
    fail(Error::backend_unavailable, "FreeType backend was not compiled");
#endif
}
FontBackendSelection FreeTypeFont::import_portable_selection(
        const PortableFontSelection& selection, const PortableFontArchive& archive) {
#if defined(SELENIS_FREETYPE) && SELENIS_FREETYPE
    BusyGuard guard(impl_->busy);
    (void)portable_font_archive_bytes(archive); validate_portable_font_selection(selection, archive);
    if (archive.backend_identity != impl_->identity || archive.face_index != impl_->options.face_index)
        fail(Error::invalid_request, "portable font rasterizer profile/version/face index differs");
    FontStyle request; request.face = selection.requested_face; request.size = selection.requested_size;
    request.flags = selection.requested_flags;
    validate_style(request, impl_->options.limits, true);
    FontBackendSelection result;
    result.library_ = impl_->library;
    result.snapshot_ = {selection.requested_face, selection.active_face, selection.requested_size, 0, selection.resource_missing};
    result.requested_flags_ = selection.requested_flags;
    if (selection.active_font) {
        const auto& captured = archive.faces.at(selection.active_font - 1);
        std::shared_ptr<Impl::Face> face;
        for (auto& loaded : impl_->faces)
            if (loaded->bytes.size() == captured.encoded_bytes && loaded->portable_sha1() == captured.encoded_sha1) {
                face = loaded; break;
            }
        if (!face) {
            std::optional<std::string> bytes;
            try { bytes = impl_->reader(captured.source); }
            catch (const std::bad_alloc&) { throw; }
            catch (const std::exception& error) {
                throw FreeTypeFontError(Error::resource_failure, "FreeType resource reader failed: " + std::string(error.what()));
            }
            catch (...) { fail(Error::resource_failure, "FreeType resource reader failed"); }
            if (!bytes) fail(Error::missing_resource, "portable font resource is missing");
            if (bytes->size() != captured.encoded_bytes)
                fail(Error::resource_failure, "portable font resource differs from its captured content");
            auto verified_sha1 = font_sha1(*bytes);
            if (verified_sha1 != captured.encoded_sha1)
                fail(Error::resource_failure, "portable font resource differs from its captured content");
            face = impl_->owned_face(std::move(*bytes), request);
            face->sha1 = std::move(verified_sha1);
        }
        result.snapshot_.active_identity = face->identity; result.face_ = std::move(face);
        result.active_size_ = selection.active_size; result.active_flags_ = selection.active_flags;
    }
    return result;
#else
    (void)selection; (void)archive;
    fail(Error::backend_unavailable, "FreeType backend was not compiled");
#endif
}
} // namespace selenis
