// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "images.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace selenis {
class SurfaceSourceOwner;
class OrdinaryLayerCacheOwner;
class OrdinaryMaskTransitionOwner;
struct LayerShaderDrawBinding;
struct Color { double r = 1, g = 1, b = 1, a = 1; };
struct FloatRect { double x = 0, y = 0, width = 1, height = 1; };
struct PixelRect { int x = 0, y = 0, width = 0, height = 0; };
// x' = a*x + c*y + tx; y' = b*x + d*y + ty. Top-left frame origin.
struct Affine2D { double a = 1, b = 0, c = 0, d = 1, tx = 0, ty = 0; };
enum class Sampling { nearest, linear };
enum class LayerBlendMode { normal = 0, additive = 1, multiply = 2, color_key = 3, screen = 4 };
struct LayerRenderStyle {
    LayerBlendMode mode = LayerBlendMode::normal;
    std::uint32_t color_key = 0; // Full held word, compared with source 0x00BBGGRR.
    int mask_vague = -1, mask_step = 0;
    bool negative = false, grayscale = false;
};
// Ordinary format-0 surface: one alpha value per logical pixel, independent
// of RGBA decoding and rule-transition semantics. Immutable resource ownership
// is shared by current/next scenes and retained composition inputs.
struct OrdinaryMaskImage {
    unsigned width = 0, height = 0;
    std::vector<unsigned char> values;
    std::string requested_resource, resolved_resource;
    // Extra immutable source pixels retained by a cache-backed alias owner.
    // Retention/checkpoint budgets charge this conservative footprint; upload
    // budgets and portable value bytes continue to count only the gray data.
    std::size_t retained_source_bytes = 0;
    // Non-gray group mask (Rev3294 CLayerSet::SetMask + DisplayChildren Rule 1):
    // provides intermediate target dimensions (width x height at origin 0,0)
    // without installing a format-0 leaf alpha mask on the composite quad.
    bool extent_only = false;
};
// Prepared stage-size grayscale values. Shared const ownership keeps the rule
// independent of source resources and lets successive frames change only step.
struct RuleTransitionMask {
    unsigned width = 0, height = 0;
    std::vector<unsigned char> values;
};
// A runtime rule tween ends at 255 + vague. Keep both endpoints within
// LayerTimeline's finite scalar domain.
inline constexpr unsigned kMaxRuleTransitionVague = 1'000'000u - 255u;
struct RuleTransitionDraw {
    std::shared_ptr<const RuleTransitionMask> mask;
    int step = 0;
    unsigned vague = 1;
};
struct DrawQuad {
    std::shared_ptr<const RgbaImage> image; // Null means a solid tinted rectangle.
    Affine2D transform;
    FloatRect bounds;
    std::optional<PixelRect> source; // Image crop; absent means the whole image.
    Color tint;
    std::optional<PixelRect> clip; // Frame coordinates, half-open, not transformed.
    Sampling sampling = Sampling::nearest;
    std::shared_ptr<const LayerShaderDrawBinding> shader;
    std::optional<RuleTransitionDraw> rule_transition;
    std::shared_ptr<const OrdinaryMaskImage> ordinary_mask;
    std::shared_ptr<OrdinaryMaskTransitionOwner> ordinary_mask_transition;
    LayerRenderStyle style;
    // Exact finite source UV rectangle; takes priority over the legacy integer crop.
    std::optional<FloatRect> source_rectangle;
    unsigned surface_format = 2; // Actual normal source format 1=RGBX, 2=straight RGBA.
    // Captured with image by the actual source sample. Immutable retained
    // draws/cache keys never reread the live source's current revision.
    std::shared_ptr<const SurfaceSourceOwner> source_owner;
    std::optional<std::uint64_t> captured_source_revision;
    std::shared_ptr<OrdinaryLayerCacheOwner> ordinary_cache;
};
struct DrawList {
    unsigned width = 0, height = 0;
    Color clear{0, 0, 0, 0};
    std::vector<DrawQuad> commands; // Ordered back to front.
};
// Frame bytes are associated (premultiplied) RGBA8, unlike straight RgbaImage.
struct PixelFrame { unsigned width = 0, height = 0; std::vector<unsigned char> pixels; };
struct RenderLimits {
    // Matches ImageLimits::max_dimension so every image the decoder admits can
    // be drawn. A backend still applies its own device limit (GL_MAX_TEXTURE_SIZE).
    unsigned max_dimension = 8192;
    std::size_t max_frame_bytes = 64 * 1024 * 1024;
    std::size_t max_commands = 4096;
    std::size_t max_textures = 256;
    std::size_t max_texture_bytes = 512 * 1024 * 1024;
};
Affine2D compose_affine(const Affine2D& parent, const Affine2D& local);
PixelRect intersect_pixels(PixelRect a, PixelRect b);
FloatRect intersect_rectangles(FloatRect a, FloatRect b);
FloatRect image_source_rectangle(const DrawQuad& quad) noexcept;
void validate_color(Color color);
void validate_affine(Affine2D transform);
void validate_sampling(Sampling sampling);
void validate_layer_render_style(const LayerRenderStyle& style);
void validate_ordinary_mask_image(const OrdinaryMaskImage& mask, RenderLimits limits = {});
void validate_rule_transition_mask(const RuleTransitionMask& mask, RenderLimits limits = {});
void validate_draw_list(const DrawList& list, RenderLimits limits = {});
// Exact immutable resource identities and ordered metadata; no pixel copies.
bool equivalent_draw_list(const DrawList& first, const DrawList& second) noexcept;
} // namespace selenis
