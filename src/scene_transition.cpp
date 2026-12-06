// SPDX-License-Identifier: GPL-3.0-or-later
#include "scene_transition.hpp"
#include "selenis/cpu_renderer.hpp"
#include "image_load_request.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
DrawList append_snapshot(DrawList current, const std::shared_ptr<const RgbaImage>& snapshot,
                         float alpha, std::optional<RuleTransitionDraw> rule, RenderLimits limits) {
    if (!std::isfinite(alpha) || alpha < 0 || alpha > 1)
        throw std::invalid_argument("transition alpha must be finite and within zero to one");
    if (!snapshot) throw std::invalid_argument("transition snapshot is missing");
    if (snapshot->width != current.width || snapshot->height != current.height)
        throw std::invalid_argument("transition snapshot dimensions differ from current");
    validate_draw_list(current, limits);
    if (current.commands.size() >= limits.max_commands)
        throw std::length_error("transition overlay exceeds command budget");
    DrawQuad overlay;
    overlay.image = snapshot;
    overlay.bounds = {0, 0, static_cast<double>(current.width), static_cast<double>(current.height)};
    overlay.tint.a = alpha;
    overlay.rule_transition = std::move(rule);
    current.commands.push_back(std::move(overlay));
    validate_draw_list(current, limits);
    return current;
}
} // namespace

bool equivalent_transition_frame(const DrawList& first, const DrawList& second) noexcept {
    return equivalent_draw_list(first, second);
}

std::shared_ptr<const RgbaImage> make_transition_snapshot(
    const DrawList& next, RenderLimits limits,
    const std::function<PixelFrame(const DrawList&,RenderLimits)>& renderer,
    const std::function<std::optional<RgbaImage>(const DrawList&,RenderLimits)>& straight_surface) {
    validate_draw_list(next, limits);
    // validate_draw_list has already checked dimensions and byte-count overflow.
    const auto bytes = static_cast<std::size_t>(next.width) * next.height * 4;
    if (bytes > limits.max_texture_bytes)
        throw std::length_error("transition snapshot exceeds texture byte budget");
    if (straight_surface) {
        auto surface=straight_surface(next,limits);
        if (surface) {
            if (surface->width!=next.width || surface->height!=next.height || surface->pixels.size()!=bytes
                || surface->texture_alpha!=TextureAlphaRole::coverage)
                throw std::invalid_argument("transition renderer returned an invalid straight RGBA surface");
            if (surface->pixels.capacity()>limits.max_frame_bytes || surface->pixels.capacity()>limits.max_texture_bytes)
                throw std::length_error("transition snapshot capacity exceeds frame or texture byte budget");
            return seal_immutable_rgba(std::make_shared<const RgbaImage>(std::move(*surface)));
        }
    }
    auto frame = renderer ? renderer(next, limits) : render_cpu(next, limits);
    if (frame.width != next.width || frame.height != next.height || frame.pixels.size() != bytes)
        throw std::invalid_argument("transition renderer returned an invalid frame shape or byte count");
    if (frame.pixels.capacity() > limits.max_frame_bytes || frame.pixels.capacity() > limits.max_texture_bytes)
        throw std::length_error("transition snapshot capacity exceeds frame or texture byte budget");

    // Half-up integer unassociation of the already quantized associated frame. This
    // preserves its associated bytes on an alpha-one transparent-frame roundtrip;
    // it does not recover the original straight source or native GPU precision.
    for (std::size_t i = 0; i < frame.pixels.size(); i += 4) {
        const auto alpha = static_cast<unsigned>(frame.pixels[i + 3]);
        if (alpha == 255) continue; // (channel * 255 + 127) / 255 == channel.
        if (alpha == 0) {
            frame.pixels[i] = frame.pixels[i + 1] = frame.pixels[i + 2] = 0;
            continue;
        }
        for (std::size_t channel = 0; channel < 3; ++channel) {
            const auto associated = static_cast<unsigned>(frame.pixels[i + channel]);
            frame.pixels[i + channel] = static_cast<unsigned char>(std::min(
                    255u, (associated * 255u + alpha / 2u) / alpha));
        }
    }
    return seal_immutable_rgba(std::make_shared<const RgbaImage>(
        RgbaImage{frame.width, frame.height, std::move(frame.pixels)}));
}

DrawList append_transition_snapshot(
    DrawList current, const std::shared_ptr<const RgbaImage>& snapshot,
    float alpha, RenderLimits limits) {
    return append_snapshot(std::move(current), snapshot, alpha, {}, limits);
}

std::shared_ptr<const RuleTransitionMask> load_rule_transition_mask(
    const Resources& resources, std::string_view key, unsigned width, unsigned height,
    ImageLoadLimits image_limits, RenderLimits render_limits) {
    if (!width || !height || !render_limits.max_dimension || !render_limits.max_frame_bytes
        || !render_limits.max_texture_bytes || width > render_limits.max_dimension
        || height > render_limits.max_dimension
        || std::size_t(width) > std::numeric_limits<std::size_t>::max() / height / 4)
        throw std::length_error("rule stage dimensions exceed render limits");
    const auto count = std::size_t(width) * height;
    if (count > render_limits.max_frame_bytes / 4 || count >= render_limits.max_texture_bytes)
        throw std::length_error("rule stage allocation exceeds render budget");
    if (!image_limits.image.max_rgba_bytes)
        throw std::invalid_argument("rule image limits must be positive");
    // Bound decoded source plus prepared mask while both are alive.
    image_limits.image.max_rgba_bytes = std::min(image_limits.image.max_rgba_bytes,
        render_limits.max_texture_bytes - count);
    detail::ImageLoadRequest request(resources, key, image_limits);
    while (auto candidate = request.next()) {
        auto decoded = request.decode(*candidate);
        if (!decoded) continue;
        if (decoded->format != ImageFormat::png || !decoded->image.opaque_gray8_source)
            throw ImageLoadError(ImageLoadErrorCode::unsupported_image, ImageLoadStage::decode,
                std::string(key), "rule mask requires an 8-bit grayscale PNG without transparency");
        auto mask = std::make_shared<RuleTransitionMask>();
        mask->width = width; mask->height = height;
        mask->values.resize(count);
        const auto& image = decoded->image;
        if (image.pixels.capacity() > render_limits.max_texture_bytes
            || mask->values.capacity() > render_limits.max_texture_bytes - image.pixels.capacity())
            throw std::length_error("rule preparation exceeds peak pixel byte budget");
        const auto row_width = static_cast<std::size_t>(width);
        const auto stage_height = static_cast<std::size_t>(height);
        const auto columns = std::min(row_width, static_cast<std::size_t>(image.width));
        const auto rows = std::min(stage_height, static_cast<std::size_t>(image.height));
        for (std::size_t y = 0; y < rows; ++y) {
            const auto* source = image.pixels.data() + y * image.width * 4;
            auto* row = mask->values.data() + y * row_width;
            for (std::size_t x = 0; x < columns; ++x)
                row[x] = source[x * 4];
            // Copy a complete aligned prefix or the remaining crop. Each
            // destination starts after the source range of that copy.
            for (std::size_t filled = columns; filled < row_width;) {
                const auto repeat = std::min(filled, row_width - filled);
                std::copy_n(row, repeat, row + filled);
                filled += repeat;
            }
        }
        for (std::size_t filled = rows; filled < stage_height;) {
            const auto repeat = std::min(filled, stage_height - filled);
            std::copy_n(mask->values.data(), repeat * row_width, mask->values.data() + filled * row_width);
            filled += repeat;
        }
        validate_rule_transition_mask(*mask, render_limits);
        return mask;
    }
    throw ImageLoadError(ImageLoadErrorCode::resource_failure, ImageLoadStage::provider,
        std::string(key), "rule mask resource does not exist");
}

DrawList append_rule_transition_snapshot(
    DrawList current, const std::shared_ptr<const RgbaImage>& snapshot,
    const std::shared_ptr<const RuleTransitionMask>& mask,
    int step, unsigned vague, RenderLimits limits) {
    return append_snapshot(std::move(current), snapshot, 1.0f, RuleTransitionDraw{mask, step, vague}, limits);
}
} // namespace selenis
