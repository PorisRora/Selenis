// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "render_types.hpp"
#include <array>

namespace selenis {

// Scalar reference rasterizer, not a GPU backend. No input or previous frame is
// modified; the returned top-down premultiplied RGBA8 buffer has sole ownership.
// Add/multiply/screen have independently evidenced native alpha rules. They
// require an opaque clear or an earlier proven opaque full-frame normal draw
// so those rules cannot break this frame contract.
PixelFrame render_cpu(const DrawList& list, RenderLimits limits = {});
enum class CpuSurfaceFormat : unsigned { rgbx = 1, rgba = 2 };
using CpuSurfacePixel = std::array<unsigned char, 4>;
struct CpuSurfaceBlend {
    LayerBlendMode mode = LayerBlendMode::normal;
    // Add/Mul/Screen/Key distinguish the unweighted native overload from the
    // weighted overload, including an explicit weight255. Layer dispatch uses
    // the unweighted overload at full opacity. Normal retains its seven-way
    // dispatcher, where weight255 selects the existing full-opacity branch.
    std::optional<unsigned> weight;
    std::uint32_t color_key = 0;
};
struct CpuSurfaceCopyRegion {
    int destination_x = 0, destination_y = 0, source_x = 0, source_y = 0;
    int width = 0, height = 0;
};
struct MutableRgbaPixels;
// Literal scalar byte kernels from Android ARM64 Rev3294 software branches.
// Formats are supplied by the actual producer, never inferred from pixel alpha.
// RGBX preserves destination byte3; Key ignores source alpha and compares low24
// source RGB against the whole supplied uint32 key. This is not a GPU formula.
CpuSurfacePixel blend_cpu_surface_pixel(CpuSurfacePixel destination, CpuSurfacePixel source,
    CpuSurfaceFormat destination_format, CpuSurfaceFormat source_format, CpuSurfaceBlend blend = {});
// Pairwise clipping advances both origins by the same offset. Validation and
// budgets precede all writes; the valid loop neither allocates nor retains
// storage. Same-storage edits reject: native overlap behavior is not established.
void blend_cpu_surfaces(RgbaImage& destination, CpuSurfaceFormat destination_format,
    const RgbaImage& source, CpuSurfaceFormat source_format, CpuSurfaceCopyRegion region,
    CpuSurfaceBlend blend = {}, RenderLimits limits = {});
// Fixed-size mutable view supplied by an admitted Surface edit token. Row
// padding is retained; the kernel cannot resize or replace its owner's storage.
void blend_cpu_surface_rows(MutableRgbaPixels destination, CpuSurfaceFormat destination_format,
    const RgbaImage& source, CpuSurfaceFormat source_format, CpuSurfaceCopyRegion region,
    CpuSurfaceBlend blend = {}, RenderLimits limits = {});
// Native Surface::Copy row duty: all four bytes, including RGBX padding, copy.
// The caller chooses Copy versus Blend using its actual format dispatcher.
void copy_cpu_surface_rows(MutableRgbaPixels destination, const RgbaImage& source,
    CpuSurfaceCopyRegion region, RenderLimits limits = {});
// Ordinary software Surface composition; returns literal RGBX/straight RGBA.
// Uses the same geometry/sampling producer as render_cpu. Format1 ignores source
// padding alpha; format2 consumes it. Masks force format2. Normal-mode byte
// arithmetic follows the pinned seven normal branches and 28 Add/Mul/Screen/Key
// branches. Custom shaders reject. Transparent RGBA destinations are supported.
RgbaImage render_cpu_surface(const DrawList& list,CpuSurfaceFormat format,RenderLimits limits = {});
// Explicit ordinary software image operations. Source/output pixels stay
// literal RGBA bytes; the result can become the next Scene image consumer.
// Scaling follows the evidenced 65535 fixed steps, rotation the integer-angle
// 10-bit origin and staged 8-bit bilinear interpolation. Out-of-source rotation
// samples are zero. No game data, GPU equivalence or arbitrary ISurface ABI.
RgbaImage scale_cpu_surface(const RgbaImage& source,FloatRect region,unsigned width,unsigned height,
    RenderLimits limits = {});
RgbaImage scale_cpu_surface_linear(const RgbaImage& source,FloatRect region,unsigned width,unsigned height,
    RenderLimits limits = {});
RgbaImage rotate_cpu_surface(const RgbaImage& source,unsigned width,unsigned height,int degrees,
    Sampling sampling,RenderLimits limits = {});

// Applies the evidenced color-key alpha replacement before any interpolation.
// Pixel RGB is unchanged; matching low24 native RGBA word -> alpha0, otherwise
// alpha255 (not the original alpha). Original image/frame ownership is retained.
// The returned draw list owns deduplicated keyed images, with peak source plus
// derived bytes charged to the same render texture budget.
DrawList prepare_layer_color_key_draws(const DrawList& list, RenderLimits limits = {});
// Associated frame admission is separate from key-source preparation: literal
// raw targets consume their own alpha equations without changing this contract.
// A transparent clear can qualify only through an earlier axis-aligned unit
// transform, full-frame normal draw with full opacity and no mask/rule/shader.
// Image alpha is inspected on each admission; mutable aliases cannot stale a memo.
void validate_associated_frame_blends(const DrawList& list, RenderLimits limits = {});

} // namespace selenis
