// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/render_types.hpp"
#include "borrowed_draw_validation.hpp"
#include "selenis/layer_shaders.hpp"
#include "borrowed_pointer_set.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <set>
#include <stdexcept>

namespace selenis {
namespace {
bool same_color(Color a, Color b) noexcept {
    return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
}
bool same_pixels(const std::optional<PixelRect>& a, const std::optional<PixelRect>& b) noexcept {
    return bool(a) == bool(b) && (!a || (a->x == b->x && a->y == b->y
        && a->width == b->width && a->height == b->height));
}
bool same_rectangle(const std::optional<FloatRect>& a, const std::optional<FloatRect>& b) noexcept {
    return bool(a) == bool(b) && (!a || (a->x == b->x && a->y == b->y
        && a->width == b->width && a->height == b->height));
}
bool same_rule(const std::optional<RuleTransitionDraw>& a,
               const std::optional<RuleTransitionDraw>& b) noexcept {
    return bool(a) == bool(b) && (!a || (a->mask == b->mask && a->step == b->step && a->vague == b->vague));
}
void coordinate(double value) {
    if (!std::isfinite(value) || std::abs(value) > 1000000)
        throw std::invalid_argument("render coordinate must be finite and within one million");
}
void rectangle(PixelRect value) {
    if (value.width < 0 || value.height < 0) throw std::invalid_argument("negative pixel rectangle extent");
}
std::size_t pixel_bytes(unsigned width, unsigned height) {
    if (!width || !height || std::size_t(width) > std::numeric_limits<std::size_t>::max() / height / 4)
        throw std::length_error("render dimensions are zero or overflow");
    return std::size_t(width) * height * 4;
}
}
void validate_color(Color color) {
    for (double value : {color.r, color.g, color.b, color.a})
        if (!std::isfinite(value) || value < 0 || value > 1)
            throw std::invalid_argument("render color must be finite in 0..1");
}
void validate_affine(Affine2D transform) {
    for (double value : {transform.a, transform.b, transform.c, transform.d, transform.tx, transform.ty}) coordinate(value);
}
void validate_sampling(Sampling sampling) {
    switch (sampling) {
    case Sampling::nearest:
    case Sampling::linear:
        return;
    default:
        throw std::invalid_argument("unknown texture sampling mode");
    }
}
void validate_layer_render_style(const LayerRenderStyle& style) {
    switch (style.mode) {
    case LayerBlendMode::normal:
    case LayerBlendMode::additive:
    case LayerBlendMode::multiply:
    case LayerBlendMode::color_key:
    case LayerBlendMode::screen: break;
    default: throw std::invalid_argument("unknown ordinary layer blend mode");
    }
    // The receiver stores the complete uint32 key. Pixel consumers compare
    // zero-extended source RGB with that word; a nonzero high byte never matches.
    // The native setter retains the complete signed H/C pair. Negative H
    // selects the original mask; H==0 and wide values are handled by each
    // actual software/GLES consumer without narrowing the held state.
}
void validate_rule_transition_mask(const RuleTransitionMask& mask, RenderLimits limits) {
    if (!limits.max_dimension || !limits.max_texture_bytes)
        throw std::invalid_argument("rule mask limits must be positive");
    if (mask.width > limits.max_dimension || mask.height > limits.max_dimension
        || mask.values.size() != pixel_bytes(mask.width, mask.height) / 4)
        throw std::invalid_argument("inconsistent or oversized rule mask");
    if (mask.values.capacity() > limits.max_texture_bytes)
        throw std::length_error("rule mask exceeds texture byte budget");
}
void validate_ordinary_mask_image(const OrdinaryMaskImage& mask, RenderLimits limits) {
    if (!limits.max_dimension || !limits.max_texture_bytes)
        throw std::invalid_argument("ordinary mask limits must be positive");
    const auto expected_bytes = pixel_bytes(mask.width,mask.height)/4;
    if (mask.width > limits.max_dimension || mask.height > limits.max_dimension
        || (mask.extent_only ? (!mask.values.empty() || mask.retained_source_bytes != 0)
                             : mask.values.size() != expected_bytes))
        throw std::invalid_argument("inconsistent or oversized ordinary alpha mask");
    if (mask.values.capacity() > limits.max_texture_bytes)
        throw std::length_error("ordinary alpha mask exceeds texture byte budget");
    for (const auto* name : {&mask.requested_resource,&mask.resolved_resource})
        if (name->size() > 1024 || name->find('\0') != name->npos)
            throw std::invalid_argument("ordinary mask resource description exceeds its byte domain");
}
Affine2D compose_affine(const Affine2D& p, const Affine2D& l) {
    validate_affine(p); validate_affine(l);
    Affine2D result{p.a*l.a+p.c*l.b, p.b*l.a+p.d*l.b, p.a*l.c+p.c*l.d, p.b*l.c+p.d*l.d,
                    p.a*l.tx+p.c*l.ty+p.tx, p.b*l.tx+p.d*l.ty+p.ty};
    validate_affine(result); return result;
}
PixelRect intersect_pixels(PixelRect a, PixelRect b) {
    rectangle(a); rectangle(b);
    using I = std::int64_t;
    const I left = std::max<I>(a.x, b.x), top = std::max<I>(a.y, b.y);
    const I right = std::min<I>(I(a.x)+a.width, I(b.x)+b.width);
    const I bottom = std::min<I>(I(a.y)+a.height, I(b.y)+b.height);
    return {static_cast<int>(left), static_cast<int>(top), static_cast<int>(std::max<I>(0, right-left)),
            static_cast<int>(std::max<I>(0, bottom-top))};
}
FloatRect intersect_rectangles(FloatRect a, FloatRect b) {
    for (const auto r : {a,b}) {
        for (const double value : {r.x,r.y,r.width,r.height}) coordinate(value);
        if (r.width < 0 || r.height < 0) throw std::invalid_argument("negative float rectangle extent");
    }
    const auto left=std::max(a.x,b.x), top=std::max(a.y,b.y);
    const auto right=std::min(a.x+a.width,b.x+b.width), bottom=std::min(a.y+a.height,b.y+b.height);
    return {left,top,std::max(0.0,right-left),std::max(0.0,bottom-top)};
}
FloatRect image_source_rectangle(const DrawQuad& quad) noexcept {
    if (quad.source_rectangle) return *quad.source_rectangle;
    if (quad.source) {
        const auto r=*quad.source;
        return {double(r.x),double(r.y),double(r.width),double(r.height)};
    }
    return quad.image ? FloatRect{0,0,double(quad.image->width),double(quad.image->height)} : FloatRect{0,0,0,0};
}
void detail::validate_transformed_bounds(const Affine2D& t,const FloatRect& r) {
    for (double value : {r.x,r.y,r.width,r.height}) coordinate(value);
    if (r.width < 0 || r.height < 0) throw std::invalid_argument("negative draw rectangle extent");
    for (double x : {r.x,r.x+r.width}) for (double y : {r.y,r.y+r.height}) {
        coordinate(t.a*x+t.c*y+t.tx); coordinate(t.b*x+t.d*y+t.ty);
    }
}
void detail::validate_borrowed_draw_list(unsigned width,unsigned height,Color clear,std::size_t count,
    RenderLimits limits,const BorrowedDrawReader& reader) {
    if (!limits.max_dimension || !limits.max_frame_bytes || !limits.max_commands || !limits.max_textures || !limits.max_texture_bytes)
        throw std::invalid_argument("render limits must be positive");
    if (width > limits.max_dimension || height > limits.max_dimension
        || width > unsigned(std::numeric_limits<int>::max()) || height > unsigned(std::numeric_limits<int>::max())
        || pixel_bytes(width,height) > limits.max_frame_bytes) throw std::length_error("render frame budget exceeded");
    validate_color(clear);
    if (count > limits.max_commands) throw std::length_error("render command budget exceeded");
    detail::BorrowedPointerSet images;
    detail::BorrowedPointerSet masks;
    detail::BorrowedPointerSet ordinary_masks;
    std::size_t texture_bytes = 0;
    const auto validate_texture_role = [](const RgbaImage& image) {
        if (image.texture_alpha != TextureAlphaRole::coverage && image.texture_alpha != TextureAlphaRole::rgbx_padding)
            throw std::invalid_argument("unknown texture alpha role");
    };
    const auto validate_storage = [&](const RgbaImage& image) {
        if (image.width > limits.max_dimension || image.height > limits.max_dimension
            || image.pixels.size() != pixel_bytes(image.width,image.height))
            throw std::invalid_argument("inconsistent or oversized render image");
    };
    const auto charge_validated_image = [&](const RgbaImage& image) {
        const auto bytes = image.pixels.capacity();
        if (images.size() + masks.size() + ordinary_masks.size() > limits.max_textures
            || bytes > limits.max_texture_bytes-texture_bytes)
            throw std::length_error("render texture budget exceeded");
        texture_bytes += bytes;
    };
    // The borrowed reader retains stable pixels for this admission. Each
    // distinct sampler is checked once, while each command checks its crop.
    const auto charge_sampler = [&](const RgbaImage* image) {
        if (!image) throw std::invalid_argument("render sampler requires an owned image");
        if (!images.insert(image)) return;
        validate_texture_role(*image);
        validate_storage(*image);
        charge_validated_image(*image);
    };
    for (std::size_t index=0;index<count;++index) {
        const auto command=reader(index);
        if (bool(command.source_owner) != bool(command.captured_source_revision)
            || (command.source_owner && !command.image))
            throw std::invalid_argument("draw source identity requires its captured pixels and revision");
        if (command.surface_format>2) throw std::invalid_argument("unknown draw source surface format");
        if (!command.scalar_valid) {
            validate_layer_render_style(command.style);
            validate_sampling(command.sampling);
            validate_affine(command.transform); validate_color(command.tint);
            detail::validate_transformed_bounds(command.transform,command.bounds);
            if (command.clip) rectangle(*command.clip);
            if (command.scalar_receipt) *command.scalar_receipt=true;
        }
        if (command.rule_transition) {
            const auto& rule = *command.rule_transition;
            if (!command.image || command.shader)
                throw std::invalid_argument("rule transition requires an ordinary owned image");
            if (!rule.mask || !rule.vague || rule.vague > kMaxRuleTransitionVague)
                throw std::invalid_argument("rule transition requires a mask and positive vague within tween bounds");
            validate_rule_transition_mask(*rule.mask, limits);
            if (rule.mask->width != command.image->width || rule.mask->height != command.image->height)
                throw std::invalid_argument("rule mask dimensions differ from foreground image");
            if (masks.insert(rule.mask.get())) {
                const auto bytes = rule.mask->values.capacity();
                if (images.size() + masks.size() + ordinary_masks.size() > limits.max_textures
                    || bytes > limits.max_texture_bytes-texture_bytes)
                    throw std::length_error("render rule texture budget exceeded");
                texture_bytes += bytes;
            }
        }
        if (command.ordinary_mask) {
            if (command.rule_transition)
                throw std::logic_error("ordinary mask cannot combine with a rule");
            const auto& mask = *command.ordinary_mask;
            validate_ordinary_mask_image(mask,limits);
            if (mask.extent_only)
                throw std::invalid_argument("extent-only group mask cannot be drawn as a leaf alpha mask");
            const auto logical_width = command.image ? double(command.image->width) : command.bounds.width;
            const auto logical_height = command.image ? double(command.image->height) : command.bounds.height;
            if (mask.width != logical_width || mask.height != logical_height)
                throw std::invalid_argument("ordinary mask logical dimensions differ from foreground");
            if (ordinary_masks.insert(&mask)) {
                const auto bytes = mask.values.capacity();
                if (images.size() + masks.size() + ordinary_masks.size() > limits.max_textures
                    || bytes > limits.max_texture_bytes-texture_bytes)
                    throw std::length_error("ordinary mask texture budget exceeded");
                texture_bytes += bytes;
            }
        }
        if (command.shader) {
            validate_layer_shader_draw_binding(*command.shader);
            for (const auto& texture : command.shader->textures) charge_sampler(texture.image.get());
        }
        if (!command.image) {
            if (command.source || command.source_rectangle) throw std::invalid_argument("solid quad cannot have an image crop");
            continue;
        }
        const auto& image = *command.image;
        const bool first_image = images.insert(&image);
        if (first_image) validate_storage(image);
        if (command.source) {
            const auto s = *command.source; rectangle(s);
            if (s.x < 0 || s.y < 0 || std::uint64_t(s.x)+s.width > image.width || std::uint64_t(s.y)+s.height > image.height)
                throw std::invalid_argument("image crop outside image");
        }
        if (command.source_rectangle) {
            const auto s=*command.source_rectangle;
            for (const auto value : {s.x,s.y,s.width,s.height}) coordinate(value);
            if (s.x < 0 || s.y < 0 || s.width < 0 || s.height < 0
                || s.x+s.width > image.width || s.y+s.height > image.height)
                throw std::invalid_argument("float image crop outside image");
        }
        if (first_image) {
            validate_texture_role(image);
            charge_validated_image(image);
        }
    }
}
void validate_draw_list(const DrawList& list,RenderLimits limits) {
    detail::validate_borrowed_draw_list(list.width,list.height,list.clear,list.commands.size(),limits,
        [&](std::size_t index) { return detail::borrow_draw_quad(list.commands[index]); });
}
bool equivalent_draw_list(const DrawList& first, const DrawList& second) noexcept {
    if (first.width != second.width || first.height != second.height
        || !same_color(first.clear, second.clear) || first.commands.size() != second.commands.size()) return false;
    for (std::size_t i = 0; i < first.commands.size(); ++i) {
        const auto& a = first.commands[i];
        const auto& b = second.commands[i];
        if (a.image != b.image || a.shader != b.shader || a.ordinary_mask != b.ordinary_mask || a.sampling != b.sampling
            || a.ordinary_mask_transition != b.ordinary_mask_transition
            || a.ordinary_cache != b.ordinary_cache
            || a.source_owner != b.source_owner || a.captured_source_revision != b.captured_source_revision
            || a.surface_format != b.surface_format
            || a.style.mode != b.style.mode || a.style.color_key != b.style.color_key
            || a.style.mask_vague != b.style.mask_vague || a.style.mask_step != b.style.mask_step
            || a.style.negative != b.style.negative || a.style.grayscale != b.style.grayscale
            || !same_rectangle(a.source_rectangle,b.source_rectangle)
            || !same_color(a.tint, b.tint) || !same_pixels(a.source, b.source) || !same_pixels(a.clip, b.clip)
            || !same_rule(a.rule_transition, b.rule_transition)) return false;
        const auto& at = a.transform; const auto& bt = b.transform;
        const auto& ar = a.bounds; const auto& br = b.bounds;
        if (at.a != bt.a || at.b != bt.b || at.c != bt.c || at.d != bt.d || at.tx != bt.tx || at.ty != bt.ty
            || ar.x != br.x || ar.y != br.y || ar.width != br.width || ar.height != br.height) return false;
    }
    return true;
}
} // namespace selenis
