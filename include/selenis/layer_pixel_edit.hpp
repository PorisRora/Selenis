// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "commands.hpp"
#include "cpu_renderer.hpp"
#include "images.hpp"
#include "surfaces.hpp"
#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace selenis {

enum class LayerPixelEditMode { empty, negative, gray, sepia, add, multiply, blend };

// The request owns original tag bytes. Only Blend consumes file/left/top;
// its resource name is decoded once by the Runtime using string_charset.
// An empty kernel still requires the caller's ordinary source preparation,
// Unload/COW/SetSurface or DeleteCache sequence.
struct LayerPixelEditRequest {
    LayerPixelEditMode mode = LayerPixelEditMode::empty;
    std::string id;
    std::string file;
    EngineCharset string_charset = EngineCharset::utf8;
    std::array<unsigned char, 4> color{}; // Storage byte order: R,G,B,A.
    std::int32_t left = 0, top = 0;
    bool has_kernel() const noexcept { return mode != LayerPixelEditMode::empty; }
};

// Native's String result is owned byte data, independent of the incoming tag
// charset. These fixed literals belong to Android ARM64 Rev3294 only.
struct LayerPixelEditResult {
    std::string native_error_bytes;
    bool ok() const noexcept { return native_error_bytes.empty(); }
};
enum class LayerPixelEditKnownFailure {
    ordinary_surface_absent, ordinary_scanline0_unavailable,
    animation_surface_absent, animation_scanline0_unavailable,
    blend_load_absent, blend_scanline0_unavailable
};
LayerPixelEditResult layer_pixel_edit_native_failure(LayerPixelEditKnownFailure failure);
enum class LayerPixelEditReceiverKind { ordinary, animation_frame };
struct LayerPixelEditConsumer {
    // Capture and retain the actual wrapper/frame receiver, separately from
    // the selected GetSurface supplier. SetSurface runs before kernel parsing.
    std::function<void(const SurfaceSource&)> publish_source;
    // Return null only for an actually absent winning resource. Provider,
    // decode, admission and unsupported alias failures remain exceptions.
    std::function<SurfaceSource(const LayerPixelEditRequest&)> load_blend;
};

// Execute the ordinary source-content lifecycle using the actual supplier and
// receiver callback. A null supplier returns the evidenced wrapper result.
// Supported source owners have dense CPU rows; unavailable native ScanLine
// results require a separate real producer and are never fabricated here.
// Exceptions preserve prior Unload/DeleteCache/SetSurface effects and RAII
// finishes any accessed edit. No generic exception becomes a native String.
LayerPixelEditResult consume_layer_pixel_edit_source(SurfaceCache& cache,
    const SurfaceSource& source, LayerPixelEditReceiverKind receiver,
    const ScriptTag& tag, const LayerPixelEditConsumer& consumer,
    ImageLimits image_limits = {}, RenderLimits render_limits = {});

// Exact case-sensitive mode selection. Unknown/missing/empty mode is an empty
// kernel; no resource lookup occurs here. Unused fields are not interpreted.
LayerPixelEditRequest parse_layer_pixel_edit(const ScriptTag& tag);

// Android ARM64 Rev3294 color conversion: base16 unsigned-long C-prefix parse,
// low32 color, and the original owned string length controls implicit alpha.
std::array<unsigned char, 4> parse_layer_pixel_edit_color(std::string_view text);

// Source editing uses admitted image bounds, independently of Stage dimensions.
RenderLimits layer_pixel_edit_render_limits(ImageLimits limits);

// The caller publishes its prepared source with SetSurface BEFORE invoking
// this kernel and finishes the edit token after success or an exception.
// Source format comes from an actual producer. Blend needs an already decoded
// image; raw1/raw1 copies all four bytes, other supported raw1/raw2 pairs use
// the literal full-alpha Normal dispatcher. Same-storage Blend is rejected.
void apply_layer_pixel_edit_rows(MutableRgbaPixels destination, unsigned destination_format,
    const LayerPixelEditRequest& request, const RgbaImage* blend_source = nullptr,
    unsigned blend_source_format = 2, ImageLimits image_limits = {}, RenderLimits render_limits = {});

} // namespace selenis
