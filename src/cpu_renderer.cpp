// SPDX-License-Identifier: GPL-3.0-or-later
#include "capture_sampling.hpp"
#include "selenis/cpu_renderer.hpp"
#include "selenis/ordinary_mask_transition.hpp"
#include "selenis/ordinary_layer_cache.hpp"
#include "selenis/layer_shaders.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>

namespace selenis {
namespace {
using Real = long double;

Real difference_of_products(Real a, Real b, Real c, Real d) {
    const Real first = a * b, second = c * d;
    return (first - second) + (std::fma(a, b, -first) - std::fma(c, d, -second));
}

unsigned char quantize(Real value) {
    return static_cast<unsigned char>(std::floor(std::clamp(value, Real(0), Real(255)) + Real(0.5)));
}

std::array<unsigned char, 4> associated(Color color) {
    const Real alpha = color.a;
    return {quantize(Real(color.r) * alpha * 255), quantize(Real(color.g) * alpha * 255),
            quantize(Real(color.b) * alpha * 255), quantize(alpha * 255)};
}

struct Inverse {
    Real a, b, c, d, denominator, tx, ty;

    bool map(Real x, Real y, Real& local_x, Real& local_y) const {
        x -= tx;
        y -= ty;
        // Axis-aligned transforms have no cross product to compensate. Keep
        // the normalized inverse and precision, avoiding four software FMAs.
        if (b == 0 && c == 0) {
            local_x = d * x / denominator;
            local_y = a * y / denominator;
        } else {
            local_x = difference_of_products(d, x, c, y) / denominator;
            local_y = difference_of_products(a, y, b, x) / denominator;
        }
        return std::isfinite(local_x) && std::isfinite(local_y);
    }
};

bool invert(Affine2D transform, Inverse& result) {
    const Real scale = std::max({std::abs(Real(transform.a)), std::abs(Real(transform.b)),
                                 std::abs(Real(transform.c)), std::abs(Real(transform.d))});
    if (scale == 0) return false;
    const Real a = Real(transform.a) / scale, b = Real(transform.b) / scale;
    const Real c = Real(transform.c) / scale, d = Real(transform.d) / scale;
    const Real determinant = difference_of_products(a, d, b, c);
    const Real denominator = scale * determinant;
    if (denominator == 0 || !std::isfinite(denominator)) return false;
    result = {a, b, c, d, denominator, transform.tx, transform.ty};
    return true;
}

PixelRect raster_bounds(const DrawQuad& command, unsigned width, unsigned height) {
    const auto& t = command.transform;
    const auto& r = command.bounds;
    Real left = width, top = height, right = 0, bottom = 0;
    for (Real x : {Real(r.x), Real(r.x) + r.width}) {
        for (Real y : {Real(r.y), Real(r.y) + r.height}) {
            const Real frame_x = Real(t.a) * x + Real(t.c) * y + t.tx;
            const Real frame_y = Real(t.b) * x + Real(t.d) * y + t.ty;
            left = std::min(left, frame_x);
            top = std::min(top, frame_y);
            right = std::max(right, frame_x);
            bottom = std::max(bottom, frame_y);
        }
    }
    // Clamp in floating point before integer conversion; include edge samples
    // conservatively, then decide coverage in the quad's local half-open bounds.
    const int x0 = static_cast<int>(std::floor(std::clamp(left, Real(0), Real(width))));
    const int y0 = static_cast<int>(std::floor(std::clamp(top, Real(0), Real(height))));
    const int x1 = static_cast<int>(std::ceil(std::clamp(right, Real(0), Real(width))));
    const int y1 = static_cast<int>(std::ceil(std::clamp(bottom, Real(0), Real(height))));
    PixelRect result{x0, y0, x1 - x0, y1 - y0};
    if (command.clip) result = intersect_pixels(result, *command.clip);
    return result;
}

struct LinearTexels {
    std::size_t first, second;
    Real fraction;
};

LinearTexels linear_texels(Real coordinate, unsigned extent) {
    // Clamp against the whole image, allowing taps beyond the source crop.
    coordinate = std::clamp(coordinate, Real(0), Real(extent - 1));
    const auto first = static_cast<std::size_t>(std::floor(coordinate));
    return {first, std::min(first + 1, std::size_t(extent - 1)), coordinate - first};
}

std::array<Real, 4> linear_sample(const RgbaImage& image, const LinearTexels& x, const LinearTexels& y) {
    const Real fx = x.fraction, fy = y.fraction;
    const auto* top_left = image.pixels.data() + (y.first * image.width + x.first) * 4;
    const auto* top_right = image.pixels.data() + (y.first * image.width + x.second) * 4;
    const auto* bottom_left = image.pixels.data() + (y.second * image.width + x.first) * 4;
    const auto* bottom_right = image.pixels.data() + (y.second * image.width + x.second) * 4;
    std::array<Real, 4> result{};
    for (std::size_t channel = 0; channel < 4; ++channel) {
        const Real top = Real(top_left[channel]) * (1 - fx) + Real(top_right[channel]) * fx;
        const Real bottom = Real(bottom_left[channel]) * (1 - fx) + Real(bottom_right[channel]) * fx;
        result[channel] = (top * (1 - fy) + bottom * fy) / 255;
    }
    return result;
}

std::array<Real, 4> linear_sample(const RgbaImage& image, Real x, Real y) {
    return linear_sample(image, linear_texels(x, image.width), linear_texels(y, image.height));
}

// Both single-channel mask types share linear/clamp texel sampling. Their
// ordinary-alpha and transition-coverage consumers remain separate below.
template<class Mask>
Real linear_mask_sample(const Mask& mask, Real x, Real y) {
    x = std::clamp(x, Real(0), Real(mask.width - 1));
    y = std::clamp(y, Real(0), Real(mask.height - 1));
    const auto x0 = static_cast<std::size_t>(std::floor(x));
    const auto y0 = static_cast<std::size_t>(std::floor(y));
    const auto x1 = std::min(x0 + 1, std::size_t(mask.width - 1));
    const auto y1 = std::min(y0 + 1, std::size_t(mask.height - 1));
    const Real fx = x - x0, fy = y - y0;
    const Real top = Real(mask.values[y0 * mask.width + x0]) * (1 - fx)
        + Real(mask.values[y0 * mask.width + x1]) * fx;
    const Real bottom = Real(mask.values[y1 * mask.width + x0]) * (1 - fx)
        + Real(mask.values[y1 * mask.width + x1]) * fx;
    return top * (1 - fy) + bottom * fy;
}

Real rule_coverage(const RuleTransitionDraw& rule, Real mask) {
    const float value = static_cast<float>(mask);
    const float step = static_cast<float>(rule.step);
    const float vague = static_cast<float>(rule.vague);
    const float low = step - vague, high = step + vague;
    if (value <= low) return 1;
    if (value >= high) return 0;
    // The official software branch produces a byte with a float32 256/(2v)
    // ramp. GLES uses its continuous normalized ramp, with separate rounding.
    const float alpha = std::floor((high - value) * (256.0f / (2.0f * vague)));
    return Real(std::clamp(alpha, 0.0f, 255.0f)) / 255;
}

unsigned char wrapped_delta(unsigned char destination,unsigned char source,unsigned weight) {
    const std::uint32_t delta=std::uint32_t(source)-std::uint32_t(destination);
    return static_cast<unsigned char>(std::uint32_t(destination)+((delta*weight)>>8));
}
void blend_normal_surface(unsigned char* destination,const std::array<unsigned char,4>& source,
    unsigned source_format,unsigned destination_format,unsigned global) {
    const unsigned old_alpha=destination[3],source_alpha=source[3];
    if (destination_format==1) {
        if (source_format==1 && global==255) {
            std::copy_n(source.data(),3,destination); return;
        }
        if (source_format==2 && !source_alpha) return;
        for (unsigned c=0;c<3;++c) {
            if (source_format==1) destination[c]=wrapped_delta(destination[c],source[c],global);
            else if (global==255) destination[c]=wrapped_delta(destination[c],source[c],source_alpha);
            else {
                const auto delta=std::uint32_t(source[c])-std::uint32_t(destination[c]);
                const auto first=(delta*global)>>8;
                destination[c]=static_cast<unsigned char>(std::uint32_t(destination[c])+((first*source_alpha)>>8));
            }
        }
        return;
    }
    if (source_format==1 && global==255) {
        std::copy_n(source.data(),3,destination); destination[3]=255; return;
    }
    if (source_format==2 && global==255) {
        const float remaining=float(255-source_alpha)/255.f;
        const float alpha=std::fma(float(old_alpha),remaining,float(source_alpha));
        if (alpha<.5f) return;
        const float retained=remaining*(float(old_alpha)/255.f);
        const float incoming=float(source_alpha)/255.f,normalizer=alpha/255.f;
        for (unsigned c=0;c<3;++c) {
            const float numerator=std::fma(float(destination[c]),retained,float(source[c])*incoming);
            destination[c]=static_cast<unsigned char>(static_cast<unsigned>(numerator/normalizer));
        }
        destination[3]=static_cast<unsigned char>(static_cast<unsigned>(alpha));
        return;
    }
    const unsigned incoming=source_format==1 ? global : (source_alpha*global)>>8;
    const unsigned remaining=255-incoming;
    const unsigned alpha=incoming+((remaining*old_alpha)>>8);
    if (!alpha) return;
    const float normalizer=float(alpha)/255.f;
    for (unsigned c=0;c<3;++c) {
        const unsigned retained=((unsigned(destination[c])*old_alpha)>>8)*remaining>>8;
        const unsigned numerator=retained+(unsigned(source[c])*incoming>>8);
        destination[c]=static_cast<unsigned char>(static_cast<unsigned>(float(numerator)/normalizer));
    }
    destination[3]=static_cast<unsigned char>(alpha);
}

void validate_cpu_blend(CpuSurfaceFormat destination_format, CpuSurfaceFormat source_format,
    const CpuSurfaceBlend& blend) {
    for (const auto format : {destination_format, source_format})
        if (format != CpuSurfaceFormat::rgbx && format != CpuSurfaceFormat::rgba)
            throw std::invalid_argument("software blend requires actual RGBX or RGBA storage");
    switch (blend.mode) {
    case LayerBlendMode::normal:
    case LayerBlendMode::additive:
    case LayerBlendMode::multiply:
    case LayerBlendMode::screen:
    case LayerBlendMode::color_key: break;
    default: throw std::invalid_argument("unknown software blend mode");
    }
    if (blend.weight && *blend.weight > 255)
        throw std::invalid_argument("software blend weight exceeds byte domain");
}

unsigned byte_product(unsigned first, unsigned second) noexcept { return (first * second) >> 8; }
unsigned char surface_quotient(unsigned numerator, unsigned alpha) noexcept {
    // Native SCVTF, FDIV(A,255), FDIV(N,normalizer), FCVTZS, STRB.
    // Keep the float32 division and low-byte store; neither /255 integer
    // arithmetic nor saturation is interchangeable with this operation.
    const float normalizer = float(alpha) / 255.f;
    return static_cast<unsigned char>(static_cast<unsigned>(float(numerator) / normalizer));
}

void blend_surface_bytes(unsigned char* destination, const CpuSurfacePixel& source,
    CpuSurfaceFormat destination_format, CpuSurfaceFormat source_format, const CpuSurfaceBlend& blend) {
    if (blend.mode == LayerBlendMode::normal) {
        blend_normal_surface(destination, source, static_cast<unsigned>(source_format),
            static_cast<unsigned>(destination_format), blend.weight.value_or(255));
        return;
    }
    const bool target_alpha = destination_format == CpuSurfaceFormat::rgba;
    const bool source_alpha = source_format == CpuSurfaceFormat::rgba;
    const bool weighted = blend.weight.has_value();
    const unsigned global = blend.weight.value_or(255), old_alpha = destination[3];
    if (blend.mode == LayerBlendMode::color_key) {
        const auto color = std::uint32_t(source[0]) | (std::uint32_t(source[1]) << 8)
            | (std::uint32_t(source[2]) << 16);
        if (color == blend.color_key) return;
        if (!weighted) {
            std::copy_n(source.data(), 3, destination);
            if (target_alpha) destination[3] = 255;
        } else if (!target_alpha) {
            for (unsigned c = 0; c < 3; ++c)
                destination[c] = wrapped_delta(destination[c], source[c], global);
        } else {
            const unsigned remaining = 255 - global;
            const unsigned alpha = global + byte_product(remaining, old_alpha);
            if (!alpha) return;
            for (unsigned c = 0; c < 3; ++c) {
                const unsigned numerator = byte_product(byte_product(destination[c], old_alpha), remaining)
                    + byte_product(source[c], global);
                destination[c] = surface_quotient(numerator, alpha);
            }
            destination[3] = static_cast<unsigned char>(alpha);
        }
        return;
    }
    if (!target_alpha) {
        // XA skips on the original source alpha, before either staged shift.
        if (source_alpha && !source[3]) return;
        for (unsigned c = 0; c < 3; ++c) {
            const unsigned foreground = source[c], background = destination[c];
            if (blend.mode == LayerBlendMode::multiply) {
                if (!source_alpha && !weighted) {
                    destination[c] = static_cast<unsigned char>(byte_product(foreground, background));
                } else {
                    unsigned complement = 255 - foreground;
                    if (weighted) complement = byte_product(complement, global);
                    if (source_alpha) complement = byte_product(complement, source[3]);
                    destination[c] = static_cast<unsigned char>(byte_product(255 - complement, background));
                }
            } else {
                unsigned contribution = foreground;
                if (weighted) contribution = byte_product(contribution, global);
                if (source_alpha) contribution = byte_product(contribution, source[3]);
                const unsigned result = blend.mode == LayerBlendMode::additive
                    ? background + contribution
                    : background + contribution - byte_product(contribution, background);
                destination[c] = static_cast<unsigned char>(std::min(255U, result));
            }
        }
        return;
    }
    // Unweighted AX has its own opaque-output formulas. Treating it as a
    // weighted alpha255 operation would introduce an extra quantization step.
    if (!source_alpha && !weighted) {
        for (unsigned c = 0; c < 3; ++c) {
            const unsigned foreground = source[c], background = destination[c];
            unsigned result = 0;
            if (blend.mode == LayerBlendMode::additive) {
                const unsigned combined = std::min(255U, foreground + background);
                result = byte_product(combined, old_alpha) + byte_product(foreground, 255 - old_alpha);
            } else {
                const unsigned retained = byte_product(background, old_alpha);
                result = blend.mode == LayerBlendMode::screen
                    ? std::min(255U, retained + byte_product(foreground, 255 - retained))
                    : byte_product(retained, foreground) + byte_product(255 - old_alpha, foreground);
            }
            destination[c] = static_cast<unsigned char>(result);
        }
        destination[3] = 255;
        return;
    }
    const unsigned incoming = source_alpha
        ? (weighted ? byte_product(source[3], global) : source[3]) : global;
    const unsigned remaining = 255 - incoming;
    const unsigned alpha = incoming + byte_product(remaining, old_alpha);
    if (!alpha) return;
    for (unsigned c = 0; c < 3; ++c) {
        const unsigned foreground = source[c], background = destination[c];
        const unsigned retained = byte_product(background, old_alpha);
        const unsigned contribution = byte_product(foreground, incoming);
        unsigned numerator = 0;
        if (blend.mode == LayerBlendMode::additive) {
            const unsigned combined = std::min(255U, foreground + background);
            numerator = byte_product(contribution, 255 - old_alpha)
                + byte_product(retained, remaining)
                + byte_product(byte_product(combined, old_alpha), incoming);
        } else if (blend.mode == LayerBlendMode::screen) {
            numerator = retained + byte_product(contribution, 255 - retained);
        } else {
            numerator = byte_product(contribution, retained) + byte_product(retained, remaining)
                + byte_product(contribution, 255 - old_alpha);
        }
        destination[c] = surface_quotient(numerator, alpha);
    }
    destination[3] = static_cast<unsigned char>(alpha);
}

void blend(unsigned char* destination, const std::array<Real, 4>& source, Color tint, LayerBlendMode mode) {
    const Real alpha = source[3] * tint.a;
    if (alpha == 0 && mode != LayerBlendMode::multiply) return;
    const Real remaining = 1 - alpha;
    const std::array<Real, 3> color{tint.r, tint.g, tint.b};
    for (std::size_t channel = 0; channel < 3; ++channel) {
        const Real straight = source[channel];
        const Real foreground = straight * color[channel] * alpha;
        const Real background = Real(destination[channel]);
        if (mode == LayerBlendMode::additive)
            destination[channel] = quantize(foreground * 255 + background);
        else if (mode == LayerBlendMode::multiply)
            destination[channel] = quantize(background * (remaining + straight * color[channel] * alpha));
        else if (mode == LayerBlendMode::screen)
            destination[channel] = quantize(background + foreground * (255 - background));
        else destination[channel] = quantize(foreground * 255 + background * remaining);
    }
    if (mode == LayerBlendMode::additive) destination[3] = quantize(alpha * alpha * 255 + destination[3]);
    else if (mode == LayerBlendMode::multiply) destination[3] = 255;
    else if (mode != LayerBlendMode::screen)
        destination[3] = quantize(alpha * 255 + Real(destination[3]) * remaining);
}
} // namespace

CpuSurfacePixel blend_cpu_surface_pixel(CpuSurfacePixel destination, CpuSurfacePixel source,
    CpuSurfaceFormat destination_format, CpuSurfaceFormat source_format, CpuSurfaceBlend blend) {
    validate_cpu_blend(destination_format, source_format, blend);
    blend_surface_bytes(destination.data(), source, destination_format, source_format, blend);
    return destination;
}

namespace {
struct SurfaceCopyClip {
    std::size_t destination_x = 0, destination_y = 0, source_x = 0, source_y = 0, width = 0, height = 0;
};
SurfaceCopyClip prepare_surface_copy(MutableRgbaPixels destination, const RgbaImage& source,
    CpuSurfaceCopyRegion region, RenderLimits limits) {
    if (region.width < 0 || region.height < 0)
        throw std::invalid_argument("negative software blend rectangle extent");
    if (!limits.max_dimension || !limits.max_frame_bytes || !limits.max_texture_bytes || !limits.max_textures)
        throw std::invalid_argument("software blend budgets must be positive");
    const auto storage_bytes = [&](unsigned width, unsigned height) {
        if (!width || !height || width > limits.max_dimension || height > limits.max_dimension
            || width > unsigned(std::numeric_limits<int>::max()) || height > unsigned(std::numeric_limits<int>::max())
            || std::size_t(width) > std::numeric_limits<std::size_t>::max() / height / 4)
            throw std::length_error("software blend dimensions exceed their bounded storage domain");
        return std::size_t(width) * height * 4;
    };
    const auto dense_destination = storage_bytes(destination.width, destination.height);
    const auto dense_source = storage_bytes(source.width, source.height);
    const auto row_bytes = std::size_t(destination.width) * 4;
    if (!destination.data || destination.row_bytes < row_bytes
        || (destination.height > 1 && destination.row_bytes
            > (std::numeric_limits<std::size_t>::max() - row_bytes) / (destination.height - 1))
        || destination.size < std::size_t(destination.height - 1) * destination.row_bytes + row_bytes
        || source.pixels.size() != dense_source)
        throw std::invalid_argument("inconsistent software blend pixel storage");
    if (dense_destination > limits.max_frame_bytes || destination.size > limits.max_frame_bytes
        || limits.max_textures < 2 || destination.size > limits.max_texture_bytes
        || source.pixels.capacity() > limits.max_texture_bytes - destination.size)
        throw std::length_error("software blend admitted storage exceeds its peak budget");
    const auto destination_begin = reinterpret_cast<std::uintptr_t>(destination.data);
    const auto source_begin = reinterpret_cast<std::uintptr_t>(source.pixels.data());
    if (destination.size > std::numeric_limits<std::uintptr_t>::max() - destination_begin
        || source.pixels.size() > std::numeric_limits<std::uintptr_t>::max() - source_begin)
        throw std::invalid_argument("software blend storage address range overflows");
    if (destination_begin < source_begin + source.pixels.size()
        && source_begin < destination_begin + destination.size)
        throw std::invalid_argument("same-storage software blending is outside the verified overlap domain");
    using I = std::int64_t;
    const I x0 = std::max({I(0), -I(region.destination_x), -I(region.source_x)});
    const I y0 = std::max({I(0), -I(region.destination_y), -I(region.source_y)});
    const I x1 = std::min({I(region.width), I(destination.width) - region.destination_x,
        I(source.width) - region.source_x});
    const I y1 = std::min({I(region.height), I(destination.height) - region.destination_y,
        I(source.height) - region.source_y});
    if (x0 >= x1 || y0 >= y1) return {};
    return {std::size_t(I(region.destination_x) + x0), std::size_t(I(region.destination_y) + y0),
        std::size_t(I(region.source_x) + x0), std::size_t(I(region.source_y) + y0),
        std::size_t(x1 - x0), std::size_t(y1 - y0)};
}
} // namespace
void blend_cpu_surface_rows(MutableRgbaPixels destination, CpuSurfaceFormat destination_format,
    const RgbaImage& source, CpuSurfaceFormat source_format, CpuSurfaceCopyRegion region,
    CpuSurfaceBlend blend, RenderLimits limits) {
    validate_cpu_blend(destination_format, source_format, blend);
    const auto area = prepare_surface_copy(destination, source, region, limits);
    for (std::size_t y = 0; y < area.height; ++y) {
        auto* target = destination.data + (area.destination_y + y) * destination.row_bytes + area.destination_x * 4;
        const auto* incoming = source.pixels.data() + ((area.source_y + y) * source.width + area.source_x) * 4;
        for (std::size_t x = 0; x < area.width; ++x, target += 4, incoming += 4) {
            const CpuSurfacePixel pixel{incoming[0], incoming[1], incoming[2], incoming[3]};
            blend_surface_bytes(target, pixel, destination_format, source_format, blend);
        }
    }
}

void copy_cpu_surface_rows(MutableRgbaPixels destination, const RgbaImage& source,
    CpuSurfaceCopyRegion region, RenderLimits limits) {
    const auto area = prepare_surface_copy(destination, source, region, limits);
    for (std::size_t y = 0; y < area.height; ++y)
        std::copy_n(source.pixels.data() + ((area.source_y + y) * source.width + area.source_x) * 4,
            area.width * 4, destination.data + (area.destination_y + y) * destination.row_bytes + area.destination_x * 4);
}

void blend_cpu_surfaces(RgbaImage& destination, CpuSurfaceFormat destination_format,
    const RgbaImage& source, CpuSurfaceFormat source_format, CpuSurfaceCopyRegion region,
    CpuSurfaceBlend blend, RenderLimits limits) {
    // The fixed view exposes the logical span. Also account for this vector's
    // reserved backing, which a caller-supplied view cannot recover itself.
    if (destination.pixels.capacity() > limits.max_frame_bytes
        || destination.pixels.capacity() > limits.max_texture_bytes
        || source.pixels.capacity() > limits.max_texture_bytes - destination.pixels.capacity())
        throw std::length_error("software blend reserved storage exceeds its peak budget");
    blend_cpu_surface_rows({destination.pixels.data(), destination.pixels.size(),
        std::size_t(destination.width) * 4, destination.width, destination.height},
        destination_format, source, source_format, region, blend, limits);
}

void validate_associated_frame_blends(const DrawList& list, RenderLimits limits) {
    if (list.clear.a == 1) return;
    const auto mixed = [](const DrawQuad& command) {
        return command.style.mode != LayerBlendMode::normal && command.style.mode != LayerBlendMode::color_key;
    };
    if (std::none_of(list.commands.begin(), list.commands.end(), mixed)) return;
    // Proof reads actual source bytes, so validate dimensions, storage and
    // caller-supplied budgets first. No rendered pixels or cache cells change.
    validate_draw_list(list, limits);
    const auto opaque_cover = [&](const DrawQuad& command) {
        if (command.style.mode != LayerBlendMode::normal || command.tint.a != 1
            || command.shader || command.ordinary_mask || command.ordinary_mask_transition || command.rule_transition)
            return false;
        const auto& t = command.transform;
        const auto& r = command.bounds;
        if (t.a != 1 || t.b != 0 || t.c != 0 || t.d != 1
            || r.x + t.tx > 0 || r.y + t.ty > 0
            || r.x + r.width + t.tx < list.width || r.y + r.height + t.ty < list.height)
            return false;
        if (command.clip) {
            const auto& clip = *command.clip;
            if (clip.x > 0 || clip.y > 0 || std::int64_t(clip.x) + clip.width < list.width
                || std::int64_t(clip.y) + clip.height < list.height) return false;
        }
        if (!command.image) return true;
        const auto source = image_source_rectangle(command);
        if (source.width <= 0 || source.height <= 0) return false;
        const auto& image = *command.image;
        if (image.texture_alpha == TextureAlphaRole::rgbx_padding) return true;
        for (std::size_t offset = 3; offset < image.pixels.size(); offset += 4)
            if (image.pixels[offset] != 255) return false;
        return true;
    };
    bool opaque = false;
    for (const auto& command : list.commands) {
        if (mixed(command) && !opaque)
            throw std::invalid_argument("ordinary blend modes require an opaque destination; use a literal raw target for transparent alpha");
        if (!opaque) opaque = opaque_cover(command);
    }
}
DrawList prepare_layer_color_key_draws(const DrawList& list, RenderLimits limits) {
    validate_draw_list(list, limits);
    for (const auto& command : list.commands) {
        if (command.style.mode == LayerBlendMode::color_key && !command.image)
            throw std::invalid_argument("color-key requires an actual foreground image");
    }
    auto prepared = list;
    std::map<std::pair<const RgbaImage*, std::uint32_t>, std::shared_ptr<const RgbaImage>> keyed;
    std::set<const RgbaImage*> originals;
    std::size_t retained = 0;
    const auto charge = [&](const std::shared_ptr<const RgbaImage>& image) {
        if (image && originals.insert(image.get()).second) {
            if (image->pixels.capacity() > limits.max_texture_bytes - retained)
                throw std::length_error("color-key original texture budget exceeded");
            retained += image->pixels.capacity();
        }
    };
    std::set<const void*> masks;
    for (const auto& command : list.commands) {
        charge(command.image);
        if (command.shader) for (const auto& texture : command.shader->textures) charge(texture.image);
        const auto charge_mask = [&](const auto* mask) {
            if (mask && masks.insert(mask).second) {
                if (mask->values.capacity() > limits.max_texture_bytes - retained)
                    throw std::length_error("color-key retained mask budget exceeded");
                retained += mask->values.capacity();
            }
        };
        charge_mask(command.ordinary_mask.get());
        if (command.rule_transition) charge_mask(command.rule_transition->mask.get());
    }
    for (auto& command : prepared.commands) {
        if (command.style.mode != LayerBlendMode::color_key || !command.image) continue;
        const auto key = std::make_pair(command.image.get(), command.style.color_key);
        auto found = keyed.find(key);
        if (found == keyed.end()) {
            // A vector copy needs at least size() bytes. Reject known byte/count
            // failures before creating the owned pixel candidate; allocator
            // capacity is still independently checked after a successful copy.
            if (command.image->pixels.size() > limits.max_texture_bytes - retained)
                throw std::length_error("color-key derived texture minimum exceeds peak budget");
            if (originals.size() + masks.size() + keyed.size() + 1 > limits.max_textures)
                throw std::length_error("color-key peak texture count budget exceeded");
            auto image = std::make_shared<RgbaImage>(*command.image);
            image->texture_alpha = TextureAlphaRole::coverage;
            if (image->pixels.capacity() > limits.max_texture_bytes - retained)
                throw std::length_error("color-key derived texture budget exceeded");
            retained += image->pixels.capacity();
            for (std::size_t offset = 0; offset < image->pixels.size(); offset += 4) {
                const auto color = std::uint32_t(image->pixels[offset])
                    | (std::uint32_t(image->pixels[offset+1]) << 8)
                    | (std::uint32_t(image->pixels[offset+2]) << 16);
                image->pixels[offset+3] = color == command.style.color_key ? 0 : 255;
            }
            found = keyed.emplace(key, std::move(image)).first;
        }
        command.image = found->second;
    }
    validate_draw_list(prepared, limits);
    return prepared;
}

namespace {
unsigned char blend_unit_byte(unsigned source, unsigned destination, unsigned alpha) {
    // Exact half-up normal blending for byte samples. No numerator/255 value
    // is a half-integer, so this preserves the generic path's quantization.
    return static_cast<unsigned char>((source * alpha + destination * (255 - alpha) + 127) / 255);
}

void blend_associated_bytes(unsigned char* target,const std::array<unsigned char,4>& foreground) {
    const unsigned alpha=foreground[3];
    if (!alpha) return;
    if (alpha==255) {
        std::copy_n(foreground.data(),3,target);
        target[3]=255;
        return;
    }
    for (unsigned channel=0;channel<3;++channel)
        target[channel]=blend_unit_byte(foreground[channel],target[channel],alpha);
    target[3]=blend_unit_byte(255,target[3],alpha);
}

bool render_associated_unit_quad(PixelFrame& frame, const DrawQuad& command, PixelRect area,
                                PreparedOrdinaryLayerCaches& ordinary_caches) {
    const auto& transform = command.transform;
    const auto& bounds = command.bounds;
    const auto integer = [](double value) { return std::floor(value) == value; };
    if ((transform.a != 1 && transform.a != -1) || (transform.d != 1 && transform.d != -1)
        || transform.b != 0 || transform.c != 0
        || !integer(transform.tx) || !integer(transform.ty) || !integer(bounds.x) || !integer(bounds.y)
        || !integer(bounds.width) || !integer(bounds.height) || command.tint.a != 1
        || command.style.mode != LayerBlendMode::normal || command.style.negative || command.style.grayscale
        || command.ordinary_mask || command.ordinary_mask_transition || command.rule_transition
        || (!command.image && command.ordinary_cache))
        return false;
    if (area.width == 0 || area.height == 0) return true;

    if (!command.image) {
        const auto pixel = associated(command.tint);
        for (int y = area.y; y < area.y + area.height; ++y) {
            auto* target = frame.pixels.data() + (std::size_t(y) * frame.width + area.x) * 4;
            for (int x = 0; x < area.width; ++x, target += 4)
                std::copy(pixel.begin(), pixel.end(), target);
        }
        return true;
    }

    const auto& image = *command.image;
    const auto crop = image_source_rectangle(command);
    if (command.sampling != Sampling::nearest || command.tint.r != 1 || command.tint.g != 1 || command.tint.b != 1
        || !integer(crop.x) || !integer(crop.y) || bounds.width != crop.width || bounds.height != crop.height)
        return false;
    // The common validator already bounds the selected crop inside the image.
    // Keep its nonnegative origin unsigned: a legacy crop may start above the
    // signed coordinate domain even though its local unit rectangle is small.
    const auto source_x = static_cast<std::size_t>(crop.x);
    const auto source_y = static_cast<std::size_t>(crop.y);

    // validate_draw_list bounds all coordinates and transformed corners to
    // +/-1,000,000 before this path, including reflected and clipped quads.
    const int tx = int(transform.tx), ty = int(transform.ty);
    const int rx = int(bounds.x), ry = int(bounds.y);
    for (int y = area.y; y < area.y + area.height; ++y) {
        const int local_y = transform.d == 1 ? y - ty - ry : ty - y - 1 - ry;
        const auto sy = source_y + static_cast<std::size_t>(local_y);
        auto* target = frame.pixels.data() + (std::size_t(y) * frame.width + area.x) * 4;
        for (int x = area.x; x < area.x + area.width; ++x, target += 4) {
            const int local_x = transform.a == 1 ? x - tx - rx : tx - x - 1 - rx;
            const auto sx = source_x + static_cast<std::size_t>(local_x);
            const auto* source = image.pixels.data() + (sy * image.width + sx) * 4;
            std::array<unsigned char, 4> foreground{source[0], source[1], source[2],
                image.texture_alpha == TextureAlphaRole::rgbx_padding ? static_cast<unsigned char>(255) : source[3]};
            // Even transparent pixels participate in the owned cache recipe.
            // Reuse its capture/publication rules for both cold and warm runs.
            if (command.ordinary_cache) foreground = ordinary_caches.capture(command, x, y, foreground);
            blend_associated_bytes(target,foreground);
        }
    }
    return true;
}

PixelFrame render_raster(const DrawList& input, RenderLimits limits,std::optional<CpuSurfaceFormat> surface) {
    // Software Key operates on literal source RGB at this call. The GLES/frame
    // reference path still owns its separate pre-interpolation alpha replacement.
    std::optional<DrawList> prepared;
    if (!surface) {
        validate_associated_frame_blends(input, limits);
        prepared = prepare_layer_color_key_draws(input, limits);
    }
    const auto& list = prepared ? *prepared : input;
    validate_draw_list(list, limits);
    for (const auto& quad : list.commands) {
        if (quad.shader) {
            // Only geometry proves this shader cannot cover a destination pixel.
            // A shader may ignore alpha or sample independently of the source UV.
            Inverse inverse{};
            if (!quad.bounds.width || !quad.bounds.height || !invert(quad.transform, inverse)) continue;
            const auto area = raster_bounds(quad, list.width, list.height);
            if (!area.width || !area.height) continue;
            throw std::logic_error("custom GLSL shaders require the GLES renderer");
        }
        else if (quad.style.mode == LayerBlendMode::color_key && !quad.image)
            throw std::invalid_argument("color-key requires an actual foreground image");
        if (surface && quad.style.mode != LayerBlendMode::normal
            && (quad.ordinary_mask || quad.rule_transition || quad.style.negative || quad.style.grayscale
                || quad.tint.r != 1 || quad.tint.g != 1 || quad.tint.b != 1))
            throw std::logic_error("software blend requires an explicitly prepared literal source; mixed source effects are unsupported");
    }
    PreparedOrdinaryMaskDraws ordinary_masks(list, limits);
    PreparedOrdinaryLayerCaches ordinary_caches(list, ordinary_masks, limits);
    PixelFrame frame{list.width, list.height, {}};
    frame.pixels.resize(std::size_t(list.width) * list.height * 4);
    const auto clear = surface
        ? std::array<unsigned char,4>{quantize(list.clear.r*255),quantize(list.clear.g*255),quantize(list.clear.b*255),
            *surface==CpuSurfaceFormat::rgbx ? static_cast<unsigned char>(255) : quantize(list.clear.a*255)}
        : associated(list.clear);
    for (std::size_t i = 0; i < frame.pixels.size(); i += 4)
        std::copy(clear.begin(), clear.end(), frame.pixels.begin() + i);

    for (const auto& command : list.commands) {
        // Shader-bearing commands reaching here passed the no-coverage check.
        if (command.shader) continue;
        const auto& r = command.bounds;
        if (r.width == 0 || r.height == 0 || command.tint.a == 0) continue;
        Real source_x = 0, source_y = 0, source_width = 0, source_height = 0;
        if (command.image) {
            const auto source=image_source_rectangle(command);
            source_x=source.x; source_y=source.y; source_width=source.width; source_height=source.height;
            if (!source_width || !source_height) continue;
        } else if (command.ordinary_mask) {
            // A solid rectangle is a virtual foreground of the mask's logical
            // dimensions; validation requires its bounds to match that size.
            source_width = command.ordinary_mask->width;
            source_height = command.ordinary_mask->height;
        }
        Inverse inverse{};
        if (!invert(command.transform, inverse)) continue;
        const PixelRect area = raster_bounds(command, frame.width, frame.height);
        ordinary_caches.begin(command, area);
        if (!surface && render_associated_unit_quad(frame, command, area, ordinary_caches)) continue;
        // Keep the generic inverse, coverage and nearest coordinates exactly.
        // Only a literal byte foreground with unmodified normal color qualifies.
        const bool byte_color=!surface && command.image && command.sampling==Sampling::nearest
            && command.tint.r==1 && command.tint.g==1 && command.tint.b==1 && command.tint.a==1
            && command.style.mode==LayerBlendMode::normal && !command.style.negative && !command.style.grayscale
            && !command.ordinary_mask && !command.ordinary_mask_transition && !command.rule_transition;
        const Real local_right = Real(r.x) + r.width, local_bottom = Real(r.y) + r.height;
        for (int y = area.y; y < area.y + area.height; ++y) {
            for (int x = area.x; x < area.x + area.width; ++x) {
                Real local_x = 0, local_y = 0;
                if (!inverse.map(Real(x) + Real(0.5), Real(y) + Real(0.5), local_x, local_y)
                    || local_x < r.x || local_x >= local_right || local_y < r.y || local_y >= local_bottom) continue;
                std::array<Real, 4> sampled{1, 1, 1, 1};
                if (command.image || command.ordinary_mask) {
                    const Real u = (local_x - Real(r.x)) / r.width;
                    const Real v = (local_y - Real(r.y)) / r.height;
                    if (!std::isfinite(u) || !std::isfinite(v) || u < 0 || u > 1 || v < 0 || v > 1) continue;
                    if (command.image) {
                        if (command.sampling == Sampling::linear) {
                            const Real sx = Real(source_x) + u * source_width - Real(0.5);
                            const Real sy = Real(source_y) + v * source_height - Real(0.5);
                            if (!std::isfinite(sx) || !std::isfinite(sy)) continue;
                            sampled = linear_sample(*command.image, sx, sy);
                        } else {
                            const auto sx = static_cast<std::size_t>(std::clamp(std::floor(source_x+u*source_width),Real(0),Real(command.image->width-1)));
                            const auto sy = static_cast<std::size_t>(std::clamp(std::floor(source_y+v*source_height),Real(0),Real(command.image->height-1)));
                            const auto* texel = command.image->pixels.data() + (sy * command.image->width + sx) * 4;
                            if (byte_color) {
                                std::array<unsigned char,4> foreground{texel[0],texel[1],texel[2],
                                    command.image->texture_alpha==TextureAlphaRole::rgbx_padding
                                        ? static_cast<unsigned char>(255) : texel[3]};
                                // Capture even transparent samples; warm cache bytes are
                                // authoritative after the source role was applied above.
                                if (command.ordinary_cache)
                                    foreground=ordinary_caches.capture(command,x,y,foreground);
                                auto* target=frame.pixels.data()+(std::size_t(y)*frame.width+x)*4;
                                blend_associated_bytes(target,foreground);
                                continue;
                            }
                            for (std::size_t channel = 0; channel < 4; ++channel) sampled[channel] = Real(texel[channel]) / 255;
                        }
                    }
                    if (command.image && command.image->texture_alpha == TextureAlphaRole::rgbx_padding) sampled[3] = 1;
                    if (command.rule_transition) {
                        const Real sx = Real(source_x) + u * source_width - Real(0.5);
                        const Real sy = Real(source_y) + v * source_height - Real(0.5);
                        sampled[3] *= rule_coverage(*command.rule_transition,
                            linear_mask_sample(*command.rule_transition->mask, sx, sy));
                    }
                    if (command.ordinary_mask) {
                        const Real sx = Real(source_x) + u * source_width - Real(0.5);
                        const Real sy = Real(source_y) + v * source_height - Real(0.5);
                        if (!std::isfinite(sx) || !std::isfinite(sy)) continue;
                        // Normal masks use foreground UV/crop and GL_LINEAR
                        // independently of the foreground's sampling policy.
                        // Preserve (F.a * m) * g: blend applies tint alpha next.
                        if (const auto* derived = ordinary_masks.sample(command))
                            sampled[3] *= sample_ordinary_mask_transition(*derived, sx, sy);
                        else sampled[3] *= linear_mask_sample(*command.ordinary_mask, sx, sy) / 255;
                    }
                }
                if (command.ordinary_cache) {
                    const auto bytes=ordinary_caches.capture(command,x,y,
                        {quantize(sampled[0]*255),quantize(sampled[1]*255),
                         quantize(sampled[2]*255),quantize(sampled[3]*255)});
                    for(unsigned c=0;c<4;++c)sampled[c]=Real(bytes[c])/255;
                }
                if (command.style.negative)
                    for (unsigned channel=0;channel<3;++channel) sampled[channel]=1-sampled[channel];
                if (command.style.grayscale) {
                    const float gray=float(sampled[0])*0.298912f+float(sampled[1])*0.586611f+float(sampled[2])*0.114478f;
                    sampled[0]=sampled[1]=sampled[2]=std::clamp(Real(gray),Real(0),Real(1));
                }
                auto* destination = frame.pixels.data() + (std::size_t(y) * frame.width + x) * 4;
                if (surface) {
                    const std::array<unsigned char,4> bytes{quantize(sampled[0]*command.tint.r*255),
                        quantize(sampled[1]*command.tint.g*255),quantize(sampled[2]*command.tint.b*255),quantize(sampled[3]*255)};
                    const unsigned source_format=command.ordinary_mask || command.rule_transition
                        ? 2 : command.surface_format;
                    if (source_format!=1 && source_format!=2)
                        throw std::logic_error("software Surface requires a real RGBX or RGBA source");
                    const float alpha=float(command.tint.a);
                    const auto global=static_cast<unsigned>(std::floor(std::fma(alpha,255.f,.5f)));
                    const CpuSurfaceBlend operation{command.style.mode,
                        global == 255 ? std::optional<unsigned>{} : std::optional<unsigned>{global},
                        command.style.color_key};
                    blend_surface_bytes(destination,bytes,*surface,static_cast<CpuSurfaceFormat>(source_format),operation);
                } else blend(destination, sampled, command.tint, command.style.mode);
            }
        }
    }
    ordinary_caches.publish();
    ordinary_masks.publish();
    return frame;
}
} // namespace
PixelFrame render_cpu(const DrawList& input,RenderLimits limits) {
    return render_raster(input,limits,{});
}
RgbaImage render_cpu_surface(const DrawList& input,CpuSurfaceFormat format,RenderLimits limits) {
    if (format!=CpuSurfaceFormat::rgbx && format!=CpuSurfaceFormat::rgba)
        throw std::invalid_argument("unknown software Surface target format");
    auto pixels=render_raster(input,limits,format);
    RgbaImage result{pixels.width,pixels.height,std::move(pixels.pixels)};
    if (format==CpuSurfaceFormat::rgbx) result.texture_alpha=TextureAlphaRole::rgbx_padding;
    return result;
}
namespace {
void validate_surface_operation(const RgbaImage& source,unsigned width,unsigned height,RenderLimits limits) {
    // The serial validation borrow does not escape or duplicate encoded pixels.
    DrawQuad quad; quad.image=std::shared_ptr<const RgbaImage>(&source,[](const RgbaImage*){});
    quad.bounds={0,0,double(source.width),double(source.height)};
    validate_draw_list({width,height,{0,0,0,0},{std::move(quad)}},limits);
}
std::int64_t fixed_floor(std::int64_t value,unsigned bits) noexcept {
    const std::int64_t unit=std::int64_t(1)<<bits;
    return value>=0 ? value/unit : -((-value+unit-1)/unit);
}
}
RgbaImage scale_cpu_surface(const RgbaImage& source,FloatRect region,unsigned width,unsigned height,RenderLimits limits) {
    validate_surface_operation(source,width,height,limits);
    for (const auto v : {region.x,region.y,region.width,region.height})
        if (!std::isfinite(v) || std::abs(v)>1000000)
            throw std::invalid_argument("software scaling rectangle exceeds finite budget");
    if (region.x<0 || region.y<0 || region.width<=0 || region.height<=0
        || region.x+region.width>source.width || region.y+region.height>source.height)
        throw std::invalid_argument("software scaling requires an in-source positive rectangle");
    const auto origin_x=static_cast<std::int64_t>(region.x*65535.0);
    const auto step_x=static_cast<std::int64_t>(region.width*65535.0/width);
    const auto step_y=static_cast<std::int64_t>(region.height*65535.0/height);
    const auto origin_y=static_cast<std::int64_t>(region.y);
    RgbaImage output{width,height,{}}; output.pixels.resize(std::size_t(width)*height*4,0);
    output.texture_alpha=source.texture_alpha;
    for (unsigned y=0;y<height;++y) for (unsigned x=0;x<width;++x) {
        const auto sx=fixed_floor(origin_x+std::int64_t(x)*step_x,16);
        const auto sy=origin_y+fixed_floor(1+std::int64_t(y)*step_y,16);
        if (sx<0 || sy<0 || sx>=source.width || sy>=source.height) continue;
        std::copy_n(source.pixels.data()+(std::size_t(sy)*source.width+std::size_t(sx))*4,4,
            output.pixels.data()+(std::size_t(y)*width+x)*4);
    }
    return output;
}
namespace {
using StraightPixel = std::array<unsigned char, 4>;
StraightPixel straight_capture_texel(const unsigned char* pixel) noexcept {
    const unsigned alpha = pixel[3];
    if (!alpha) return {};
    if (alpha == 255) return {pixel[0],pixel[1],pixel[2],255};
    auto straight = [alpha](unsigned value) {
        return static_cast<unsigned char>((value * 255 + alpha / 2) / alpha);
    };
    return {straight(pixel[0]),straight(pixel[1]),straight(pixel[2]),pixel[3]};
}
void sample_capture(const RgbaImage& image, const LinearTexels& x, const LinearTexels& y,
                    unsigned char* dst) {
    const auto* pixels=image.pixels.data();
    const auto* upper=pixels+4*y.first*image.width;
    const auto* lower=pixels+4*y.second*image.width;
    const auto tl=straight_capture_texel(upper+4*x.first), tr=straight_capture_texel(upper+4*x.second);
    const auto bl=straight_capture_texel(lower+4*x.first), br=straight_capture_texel(lower+4*x.second);
    for (unsigned c=0;c<4;++c) {
        if (tl[c]==tr[c] && tl[c]==bl[c] && tl[c]==br[c]) { dst[c]=tl[c]; continue; }
        const double fx=static_cast<double>(x.fraction), fy=static_cast<double>(y.fraction);
        const double top=tl[c]*(1-fx)+tr[c]*fx, bottom=bl[c]*(1-fx)+br[c]*fx;
        const double value=top*(1-fy)+bottom*fy;
        const double base=std::floor(value);
        // All terms are positive and bounded by 255. This margin exceeds
        // accumulated binary64 error. Only ambiguous half ties need the
        // original extended-precision normalization and rounding.
        if (std::abs((value-base)-0.5)>1e-9) {
            dst[c]=static_cast<unsigned char>(base + (value-base>0.5));
        } else {
            const Real a=Real(tl[c])*(1-x.fraction)+Real(tr[c])*x.fraction;
            const Real b=Real(bl[c])*(1-x.fraction)+Real(br[c])*x.fraction;
            const Real n=(a*(1-y.fraction)+b*y.fraction)/255;
            dst[c]=static_cast<unsigned char>(std::lround(std::clamp(n,Real(0),Real(1))*255));
        }
    }
}
template<bool Associated>
RgbaImage scale_linear_surface(const RgbaImage& source,FloatRect region,unsigned width,unsigned height,RenderLimits limits) {
    validate_surface_operation(source,width,height,limits);
    for (const auto value : {region.x,region.y,region.width,region.height})
        if (!std::isfinite(value) || std::abs(value)>1000000)
            throw std::invalid_argument("software scaling rectangle exceeds finite budget");
    if (region.x<0 || region.y<0 || region.width<=0 || region.height<=0
        || region.x+region.width>source.width || region.y+region.height>source.height)
        throw std::invalid_argument("software scaling requires an in-source positive rectangle");
    RgbaImage output{width,height,{}};
    output.pixels.resize(std::size_t(width)*height*4);
    output.texture_alpha=source.texture_alpha;
    // Native BiLinearScaling arithmetic is unknown; use Bridge pixel centers and clamped taps.
    std::vector<LinearTexels> columns;
    columns.reserve(width);
    for (unsigned x = 0; x < width; ++x) {
        const double coordinate = region.x + (double(x) + 0.5) * region.width / width - 0.5;
        columns.push_back(linear_texels(coordinate, source.width));
    }
    for (unsigned y = 0; y < height; ++y) {
        const double coordinate = region.y + (double(y) + 0.5) * region.height / height - 0.5;
        const auto row = linear_texels(coordinate, source.height);
        for (unsigned x = 0; x < width; ++x) {
            const auto offset = (std::size_t(y) * width + x) * 4;
            if constexpr (Associated) {
                sample_capture(source,columns[x],row,output.pixels.data()+offset);
                continue;
            }
            const auto sample = linear_sample(source, columns[x], row);
            for (unsigned channel = 0; channel < 4; ++channel)
                output.pixels[offset + channel] = static_cast<unsigned char>(
                    std::lround(std::clamp(sample[channel], Real(0), Real(1)) * 255));
        }
    }
    return output;
}
} // namespace
RgbaImage scale_cpu_surface_linear(const RgbaImage& source,FloatRect region,unsigned width,unsigned height,RenderLimits limits) {
    return scale_linear_surface<false>(source,region,width,height,limits);
}
RgbaImage scale_associated_cpu_surface_linear(const RgbaImage& source,FloatRect region,unsigned width,unsigned height,RenderLimits limits) {
    return scale_linear_surface<true>(source,region,width,height,limits);
}
RgbaImage rotate_cpu_surface(const RgbaImage& source,unsigned width,unsigned height,int degrees,Sampling sampling,RenderLimits limits) {
    validate_surface_operation(source,width,height,limits); validate_sampling(sampling);
    if (degrees<-1000000 || degrees>1000000) throw std::invalid_argument("software rotation exceeds bounded angle domain");
    const float radians=(float(360-degrees)*3.1415927f)/180.f;
    const auto cosine=static_cast<std::int64_t>(std::cos(radians)*1024.f);
    const auto sine=static_cast<std::int64_t>(std::sin(radians)*1024.f);
    const auto dx=1-std::int64_t(width/2),dy=1-std::int64_t(height/2);
    const auto ox=std::int64_t(source.width/2)*1024+cosine*dx-sine*dy;
    const auto oy=std::int64_t(source.height/2)*1024+sine*dx+cosine*dy;
    RgbaImage output{width,height,{}}; output.pixels.resize(std::size_t(width)*height*4,0);
    output.texture_alpha=source.texture_alpha;
    for (unsigned y=0;y<height;++y) for (unsigned x=0;x<width;++x) {
        const auto fx=ox+std::int64_t(x)*cosine-std::int64_t(y)*sine;
        const auto fy=oy+std::int64_t(x)*sine+std::int64_t(y)*cosine;
        const auto sx=fixed_floor(fx,10),sy=fixed_floor(fy,10);
        if (sx<0 || sy<0 || sx>=source.width || sy>=source.height) continue;
        auto* target=output.pixels.data()+(std::size_t(y)*width+x)*4;
        const auto* a=source.pixels.data()+(std::size_t(sy)*source.width+std::size_t(sx))*4;
        if (sampling==Sampling::nearest) { std::copy_n(a,4,target); continue; }
        const auto x1=std::min(std::size_t(sx)+1,std::size_t(source.width-1));
        const auto y1=std::min(std::size_t(sy)+1,std::size_t(source.height-1));
        const auto* b=source.pixels.data()+(std::size_t(sy)*source.width+x1)*4;
        const auto* c=source.pixels.data()+(y1*source.width+std::size_t(sx))*4;
        const auto* d=source.pixels.data()+(y1*source.width+x1)*4;
        const auto wx=static_cast<unsigned>((fx&1023)>>2),wy=static_cast<unsigned>((fy&1023)>>2);
        for (unsigned channel=0;channel<4;++channel)
            target[channel]=wrapped_delta(wrapped_delta(a[channel],b[channel],wx),wrapped_delta(c[channel],d[channel],wx),wy);
    }
    return output;
}
} // namespace selenis
