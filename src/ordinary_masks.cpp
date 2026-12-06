// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/image_loader.hpp"
#include "image_load_request.hpp"
#include <algorithm>
#include <limits>

namespace selenis {
OrdinaryMaskLoadResult load_ordinary_mask(const Resources& resources,
    std::string_view resolved_key, ImageLoadLimits limits,
    RenderLimits render_limits, std::string_view requested_resource) {
    if (!render_limits.max_dimension || !render_limits.max_texture_bytes)
        throw std::invalid_argument("ordinary mask limits must be positive");
    const auto peak_rgba_budget = (render_limits.max_texture_bytes/5)*4;
    if (!peak_rgba_budget) throw std::length_error("ordinary mask decode has no peak pixel budget");
    limits.image.max_rgba_bytes = std::min(limits.image.max_rgba_bytes,peak_rgba_budget);
    detail::ImageLoadRequest request(resources,resolved_key,limits);
    while (auto candidate = request.next()) {
        auto decoded = request.decode(*candidate);
        if (!decoded) continue;
        if (decoded->format != ImageFormat::png || !decoded->image.opaque_gray8_source)
            return {OrdinaryMaskLoadKind::other_format,{}};
        const auto& image = decoded->image;
        if (!image.width || !image.height || image.width > render_limits.max_dimension
            || image.height > render_limits.max_dimension
            || std::size_t(image.width) > render_limits.max_texture_bytes / image.height)
            throw std::length_error("ordinary mask dimensions exceed render budget");
        const auto bytes = std::size_t(image.width) * image.height;
        if (image.pixels.capacity() > render_limits.max_texture_bytes
            || bytes > render_limits.max_texture_bytes - image.pixels.capacity())
            throw std::length_error("ordinary mask decode exceeds peak pixel budget");
        auto mask = std::make_shared<OrdinaryMaskImage>();
        mask->width = image.width; mask->height = image.height;
        mask->requested_resource = requested_resource.empty() ? resolved_key : requested_resource;
        mask->resolved_resource = candidate->key;
        mask->values.resize(bytes);
        if (mask->values.capacity() > render_limits.max_texture_bytes - image.pixels.capacity())
            throw std::length_error("ordinary mask allocation exceeds peak pixel budget");
        for (std::size_t index = 0; index < bytes; ++index)
            mask->values[index] = image.pixels[index*4];
        validate_ordinary_mask_image(*mask,render_limits);
        return {OrdinaryMaskLoadKind::alpha8,std::move(mask)};
    }
    return {OrdinaryMaskLoadKind::missing,{}};
}
} // namespace selenis
