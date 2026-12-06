// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/ordinary_mask_transition.hpp"
#include "selenis/layer_shaders.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <tuple>

namespace selenis {
namespace {
std::int32_t signed_word(std::uint32_t value) noexcept {
    return value <= std::uint32_t(INT32_MAX) ? std::int32_t(value)
        : std::int32_t(std::int64_t(value) - (std::int64_t(1) << 32));
}
std::int32_t truncate_arm_float(float value) noexcept {
    // FCVTZS saturates outside the signed result domain and maps NaN to zero.
    if (std::isnan(value)) return 0;
    if (value >= 2147483648.0f) return INT32_MAX;
    if (value <= -2147483648.0f) return INT32_MIN;
    return static_cast<std::int32_t>(value);
}
unsigned char transitioned(unsigned char byte, int vague, int step) noexcept {
    const auto low = signed_word(std::uint32_t(step) - std::uint32_t(vague));
    const auto high = signed_word(std::uint32_t(step) + std::uint32_t(vague));
    if (std::int32_t(byte) <= low) return 255;
    if (std::int32_t(byte) >= high) return 0;
    // H==0 has no interior. All arithmetic that native performs in W registers
    // is explicit modulo 2^32, without signed C++ overflow or negative shifts.
    const auto twice = signed_word(std::uint32_t(vague) << 1);
    const auto distance = signed_word(std::uint32_t(high) - std::uint32_t(byte));
    const float factor = 256.0f / static_cast<float>(twice);
    const float alpha = static_cast<float>(distance) * factor;
    return static_cast<unsigned char>(std::uint32_t(truncate_arm_float(alpha)) & 255u);
}
}
OrdinaryMaskTransitionOwner::Prepared OrdinaryMaskTransitionOwner::prepare(
        std::shared_ptr<const OrdinaryMaskImage> source, int vague, int step,
        SurfaceSourceFormat format, RenderLimits limits, std::size_t allocation_budget) const {
    if (!source || vague < 0) return {};
    validate_ordinary_mask_image(*source, limits);
    if (format != SurfaceSourceFormat::gray8 && format != SurfaceSourceFormat::rgba)
        throw std::invalid_argument("derived ordinary mask requires gray8 or RGBA output");
    if (source_.lock() == source && vague_ == vague && step_ == step && format_ == format && output_) {
        if (output_->pixel_bytes() > limits.max_texture_bytes)
            throw std::length_error("retained derived mask exceeds active texture budget");
        return {std::move(source), vague, step, format, output_};
    }
    const auto pixels = std::size_t(source->width) * source->height;
    const auto channels = format == SurfaceSourceFormat::gray8 ? std::size_t(1) : std::size_t(4);
    if (pixels > limits.max_texture_bytes / channels || pixels > allocation_budget / channels)
        throw std::length_error("derived mask exceeds texture byte budget");
    SurfaceSource output;
    if (format == SurfaceSourceFormat::gray8) {
        OrdinaryMaskImage image; image.width = source->width; image.height = source->height;
        image.values.resize(pixels);
        for (std::size_t i = 0; i < pixels; ++i) image.values[i] = transitioned(source->values[i], vague, step);
        output = SurfaceSourceOwner::from_gray(std::move(image), limits);
    } else {
        RgbaImage image; image.width = source->width; image.height = source->height;
        image.pixels.resize(pixels * 4, 0);
        // TransitionMask only writes destination alpha. Keep the held RGB on
        // matching allocations; a fresh project's otherwise unused RGB is zero.
        if (output_ && output_->format() == SurfaceSourceFormat::rgba
            && output_->width() == source->width && output_->height() == source->height)
            image.pixels = output_->sample().rgba->pixels;
        for (std::size_t i = 0; i < pixels; ++i) image.pixels[i * 4 + 3] = transitioned(source->values[i], vague, step);
        ImageLimits image_limits; image_limits.max_dimension = limits.max_dimension;
        image_limits.max_rgba_bytes = limits.max_texture_bytes;
        output = SurfaceSourceOwner::from_rgba(std::move(image), SurfaceSourceFormat::rgba, image_limits);
    }
    return {std::move(source), vague, step, format, std::move(output)};
}
void OrdinaryMaskTransitionOwner::publish(const Prepared& prepared) noexcept {
    if (!prepared.output) return;
    source_ = prepared.source; vague_ = prepared.vague; step_ = prepared.step;
    format_ = prepared.format; output_ = prepared.output;
}
SurfaceSource OrdinaryMaskTransitionOwner::derived_surface() const noexcept { return output_; }
PreparedOrdinaryMaskDraws::PreparedOrdinaryMaskDraws(const DrawList& draw, RenderLimits limits)
    : first_(draw.commands.data()) {
    validate_draw_list(draw, limits);
    if (std::none_of(draw.commands.begin(), draw.commands.end(), [](const auto& quad) {
            return quad.ordinary_mask && quad.style.mask_vague >= 0; })) return;
    if (draw.commands.size() > limits.max_frame_bytes / sizeof(Entry))
        throw std::length_error("mask preparation metadata exceeds frame budget");
    entries_.resize(draw.commands.size());
    std::set<const void*> charged;
    std::size_t bytes = 0, textures = 0;
    const auto charge = [&](const void* identity, std::size_t capacity) {
        if (!identity || !charged.insert(identity).second) return;
        if (textures == limits.max_textures || capacity > limits.max_texture_bytes - bytes)
            throw std::length_error("original and derived mask peak texture budget exceeded");
        ++textures; bytes += capacity;
    };
    for (const auto& quad : draw.commands) {
        if (quad.image) charge(quad.image.get(), quad.image->pixels.capacity());
        if (quad.ordinary_mask) charge(quad.ordinary_mask.get(), quad.ordinary_mask->values.capacity());
        if (quad.rule_transition) charge(quad.rule_transition->mask.get(), quad.rule_transition->mask->values.capacity());
        if (quad.shader) for (const auto& texture : quad.shader->textures)
            charge(texture.image.get(), texture.image->pixels.capacity());
        if (quad.ordinary_mask_transition) {
            const auto held = quad.ordinary_mask_transition->derived_surface();
            if (held) charge(held->pixel_backing_identity(), held->pixel_bytes());
        }
    }
    using Key = std::tuple<const OrdinaryMaskTransitionOwner*, const OrdinaryMaskImage*, int, int>;
    std::map<Key, OrdinaryMaskTransitionOwner::Prepared> prepared;
    for (std::size_t i = 0; i < draw.commands.size(); ++i) {
        const auto& quad = draw.commands[i];
        if (!quad.ordinary_mask || quad.style.mask_vague < 0) continue;
        auto& entry = entries_[i];
        entry.owner = quad.ordinary_mask_transition ? quad.ordinary_mask_transition
            : std::make_shared<OrdinaryMaskTransitionOwner>();
        const auto key = Key{entry.owner.get(), quad.ordinary_mask.get(), quad.style.mask_vague, quad.style.mask_step};
        auto found = prepared.find(key);
        if (found == prepared.end()) {
            // Reject the known allocation peak before constructing a new mask.
            const auto available = textures == limits.max_textures ? 0 : limits.max_texture_bytes - bytes;
            const auto candidate = entry.owner->prepare(quad.ordinary_mask, quad.style.mask_vague,
                quad.style.mask_step, SurfaceSourceFormat::gray8, limits, available);
            charge(candidate.output->pixel_backing_identity(), candidate.output->pixel_bytes());
            found = prepared.emplace(key, candidate).first;
        }
        entry.prepared = found->second;
        entry.sample = entry.prepared.output->sample();
    }
}
const SurfaceSourceSample* PreparedOrdinaryMaskDraws::sample(const DrawQuad& quad) const noexcept {
    if(!first_ || entries_.empty())return nullptr;
    const auto index = std::size_t(&quad - first_);
    return index < entries_.size() && entries_[index].sample.owner ? &entries_[index].sample : nullptr;
}
void PreparedOrdinaryMaskDraws::publish() noexcept {
    for (const auto& entry : entries_) if (entry.owner) entry.owner->publish(entry.prepared);
}
long double sample_ordinary_mask_transition(const SurfaceSourceSample& sample, long double x, long double y) {
    if (!sample.width || !sample.height || (!sample.gray && !sample.rgba))
        throw std::logic_error("derived mask has no actual pixel source");
    x = std::clamp(x, 0.0L, static_cast<long double>(sample.width - 1));
    y = std::clamp(y, 0.0L, static_cast<long double>(sample.height - 1));
    const auto x0 = std::size_t(std::floor(x)), y0 = std::size_t(std::floor(y));
    const auto x1 = std::min(x0 + 1, std::size_t(sample.width - 1));
    const auto y1 = std::min(y0 + 1, std::size_t(sample.height - 1));
    const auto alpha = [&](std::size_t px, std::size_t py) -> long double {
        const auto index = py * sample.width + px;
        return sample.gray ? sample.gray->values[index] : sample.rgba->pixels[index * 4 + 3];
    };
    const long double fx = x - x0, fy = y - y0;
    return ((alpha(x0,y0) * (1-fx) + alpha(x1,y0) * fx) * (1-fy)
        + (alpha(x0,y1) * (1-fx) + alpha(x1,y1) * fx) * fy) / 255;
}
} // namespace selenis
