// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "text_layers.hpp"
#include "resources.hpp"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace selenis {
struct FontStyle;
struct PortableFontArchive;
struct PortableFontSelection;

enum class FreeTypeFontProfile { observedCellNoHinting, PixelDefault };
// FaceNotdef loads glyph index 0 from the same selected Unicode memory face.
// It does not search another face or synthesize a replacement character.
enum class FreeTypeMissingGlyphPolicy { Reject, FaceNotdef };
enum class FreeTypeFontErrorCode {
    backend_unavailable, invalid_request, unsupported_style, missing_resource,
    resource_failure, invalid_font, unsupported_font, missing_glyph,
    rasterization_failed, budget_exceeded, reentrant_access
};
class FreeTypeFontError final : public std::runtime_error {
public:
    FreeTypeFontError(FreeTypeFontErrorCode code, std::string message, int native_error = 0);
    FreeTypeFontErrorCode code() const noexcept { return code_; }
    int native_error() const noexcept { return native_error_; }
private:
    FreeTypeFontErrorCode code_;
    int native_error_;
};

struct FreeTypeFontLimits {
    std::size_t max_font_bytes = 32 * 1024 * 1024;
    std::size_t max_total_font_bytes = 64 * 1024 * 1024;
    std::size_t max_faces = 16;
    std::size_t max_cached_glyphs = 8192;
    std::size_t max_cached_rgba_bytes = 64 * 1024 * 1024;
    std::size_t max_glyph_rgba_bytes = 16 * 1024 * 1024;
    unsigned max_glyph_dimension = 2048;
    unsigned max_size = 512;
};
struct FreeTypeFontOptions {
    FreeTypeFontProfile profile = FreeTypeFontProfile::observedCellNoHinting;
    unsigned face_index = 0;
    FreeTypeFontLimits limits;
    FreeTypeMissingGlyphPolicy missing_glyph_policy = FreeTypeMissingGlyphPolicy::Reject;
};
struct FreeTypeFontMetrics {
    // Instance-local identity established by exact owned-byte comparison, not a digest.
    std::uint64_t content_identity = 0;
    unsigned face_index = 0, units_per_em = 0, x_ppem = 0, y_ppem = 0;
    int ascender_units = 0, descender_units = 0;
    double cell_ascender = 0, cell_height = 0, baseline = 0;
    std::uint32_t load_flags = 0;
};
struct FreeTypeFontStats {
    std::size_t faces = 0, font_bytes = 0, glyphs = 0, rgba_bytes = 0;
    // Unique faces retained by live/staged selections; counts owned encoded
    // bytes, not FreeType's internal allocations or measured process RSS.
    std::size_t selected_faces = 0, selected_font_bytes = 0;
};

// The byte view begins at the allocation's low address. Negative pitch means
// the first displayed row is at (rows-1)*abs(pitch), as in FT_Bitmap_Convert.
enum class FreeTypeBitmapMode { grayscale, mono };
struct FreeTypeBitmapView {
    std::string_view bytes;
    unsigned width = 0, rows = 0;
    int pitch = 0;
    FreeTypeBitmapMode mode = FreeTypeBitmapMode::grayscale;
    unsigned num_grays = 256;
};
RgbaImage freetype_bitmap_rgba(const FreeTypeBitmapView& bitmap,
                             std::uint32_t color = 0xffffff, ImageLimits limits = {});
// Ordinary 256-level grayscale decoration contract. Output and immutable
// shadow workspace are charged independently; unsupported formats fail.
RgbaImage freetype_bitmap_rgba(const FreeTypeBitmapView& bitmap,
                             const FontStyle& style, ImageLimits limits,
                             std::size_t max_shadow_workspace_bytes = 16 * 1024 * 1024,
                             std::size_t max_neighborhood_visits = 64 * 1024 * 1024);
bool freetype_font_available() noexcept;

// Serial, non-reentrant resource rasterizer. Reader receives the exact face
// string; ResourceLoader/magic-path expansion belongs to the caller.
class FreeTypeFont final {
public:
    using ResourceReader = std::function<std::optional<std::string>(std::string_view)>;
    using ResourceIdentity = std::function<std::optional<ImmutableResourceIdentity>(std::string_view)>;
    // Only explicit immutable provider identities allow reuse before reading.
    // Default/custom mutable readers keep their original read-on-every-call behavior.
    explicit FreeTypeFont(ResourceReader reader, FreeTypeFontOptions options = {}, ResourceIdentity identity = {});
    ~FreeTypeFont();
    FreeTypeFont(const FreeTypeFont&) = delete;
    FreeTypeFont& operator=(const FreeTypeFont&) = delete;
    FreeTypeFont(FreeTypeFont&&) = delete;
    FreeTypeFont& operator=(FreeTypeFont&&) = delete;

    // Immutable per-character RGBA. The integrating owner packs a whole print
    // into one owned atlas before publishing; whitespace has no image.
    FontLayoutGlyph resolve(char32_t code, const FontStyle& style);
    // Ordinary print only. Nullopt keeps the previous backend (or cold null).
    // Other resource/font/budget errors remain errors. Mutate a private candidate.
    void select_for_print(const FontStyle& style, FontBackendSelection& selection);
    // False skips this block's main characters after a normal Init failure.
    // A recorded identical request needs no new Init, even after a failure.
    // Both requested state and retained backend belong to a private candidate.
    bool begin_block(const FontStyle& style, FontBackendSelection& selection);
    FontLayoutGlyph resolve_selected(char32_t code, const FontStyle& style,
                                    const FontBackendSelection& selection,
                                    const FontCache* imported_cache = nullptr);
    // Tests this rasterizer's private library lease, including a cold missing
    // selection. This is not proof of a selected face or native renderer backend;
    // resolve_selected separately checks the actual face before cache lookup.
    bool has_selected_backend(const FontBackendSelection& selection) const noexcept;
    FreeTypeFontMetrics metrics(const FontStyle& style);
    std::string version() const;
    std::string_view profile_identity() const noexcept;
    FreeTypeFontProfile profile() const noexcept;
    FreeTypeMissingGlyphPolicy missing_glyph_policy() const noexcept;
    FreeTypeFontStats stats() const noexcept;
    // Releases memoized pixels and unselected faces. Live selections keep their
    // faces charged against the same font/cache budgets until released.
    void clear_cache();
    // Import reads through ResourceReader and admits only an exact content match.
    PortableFontArchive portable_archive_identity() const;
    PortableFontSelection export_portable_selection(const FontBackendSelection& selection,
                                                    PortableFontArchive& archive) const;
    FontBackendSelection import_portable_selection(const PortableFontSelection& selection,
                                                   const PortableFontArchive& archive);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace selenis
