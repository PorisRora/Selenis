// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/layer_hit.hpp"
#include <cmath>
#include <limits>

namespace selenis {
namespace {
bool float_domain(double value) noexcept {
    return std::isfinite(value) && std::abs(value) <= std::numeric_limits<float>::max();
}
bool affine_domain(const Affine2D& matrix) noexcept {
    return float_domain(matrix.a) && float_domain(matrix.b) && float_domain(matrix.c)
        && float_domain(matrix.d) && float_domain(matrix.tx) && float_domain(matrix.ty);
}
Affine2D float_matrix(const Affine2D& matrix) noexcept {
    return {static_cast<float>(matrix.a), static_cast<float>(matrix.b),
            static_cast<float>(matrix.c), static_cast<float>(matrix.d),
            static_cast<float>(matrix.tx), static_cast<float>(matrix.ty)};
}
long double determinant(const Affine2D& matrix) noexcept {
    return static_cast<long double>(matrix.a) * matrix.d
        - static_cast<long double>(matrix.b) * matrix.c;
}
LayerHitResult result(LayerHitStatus status, Point local = {}) noexcept {
    return {status, local, std::nullopt, std::nullopt};
}
} // namespace

std::optional<Affine2D> inverse_layer_hit_transform(const Affine2D& forward) noexcept {
    if (!affine_domain(forward)) return std::nullopt;
    const auto matrix = float_matrix(forward);
    const auto det = determinant(matrix);
    if (det == 0 || !std::isfinite(det)) return std::nullopt;
    const long double a = matrix.d / det, b = -matrix.b / det;
    const long double c = -matrix.c / det, d = matrix.a / det;
    const long double tx = -(a * matrix.tx + c * matrix.ty);
    const long double ty = -(b * matrix.tx + d * matrix.ty);
    for (const auto value : {a, b, c, d, tx, ty})
        if (!std::isfinite(value) || std::abs(value) > std::numeric_limits<float>::max())
            return std::nullopt;
    const Affine2D inverse{static_cast<float>(a), static_cast<float>(b),
                           static_cast<float>(c), static_cast<float>(d),
                           static_cast<float>(tx), static_cast<float>(ty)};
    if (determinant(inverse) == 0) return std::nullopt;
    return inverse;
}

namespace {
LayerHitResult query(RawLayerPoint raw, const LayerHitGeometry& geometry,
                     unsigned surface_width, unsigned surface_height,
                     const RgbaImage* rgba, std::optional<std::uint8_t> filled_alpha,
                     std::uint32_t threshold, LayerHitLimits limits) noexcept {
    if (!limits.max_surface_dimension || limits.max_surface_dimension > 8192
        || !limits.max_rgba_bytes || limits.max_rgba_bytes > 64 * 1024 * 1024)
        return result(LayerHitStatus::invalid_limits);
    if (!affine_domain(geometry.inverse) || !float_domain(geometry.width)
        || !float_domain(geometry.height) || geometry.width < 0 || geometry.height < 0
        || !float_domain(geometry.source_offset.x) || !float_domain(geometry.source_offset.y))
        return result(LayerHitStatus::invalid_geometry);
    const auto inverse = float_matrix(geometry.inverse);
    if (determinant(inverse) == 0) return result(LayerHitStatus::singular_transform);
    if (!surface_width || !surface_height
        || surface_width > limits.max_surface_dimension || surface_height > limits.max_surface_dimension
        || std::size_t(surface_width) > std::numeric_limits<std::size_t>::max() / surface_height / 4)
        return result(LayerHitStatus::invalid_surface);
    const auto bytes = std::size_t(surface_width) * surface_height * 4;
    if (bytes > limits.max_rgba_bytes || (rgba && rgba->pixels.size() != bytes))
        return result(LayerHitStatus::invalid_surface);

    // Use raw integer pixel centers once. Drag's float GetPosition is a distinct API.
    const float center_x = static_cast<float>(raw.x) + 0.5f;
    const float center_y = static_cast<float>(raw.y) + 0.5f;
    const float local_x = static_cast<float>(inverse.a) * center_x
        + static_cast<float>(inverse.c) * center_y + static_cast<float>(inverse.tx);
    const float local_y = static_cast<float>(inverse.b) * center_x
        + static_cast<float>(inverse.d) * center_y + static_cast<float>(inverse.ty);
    const Point local{local_x, local_y};
    if (!std::isfinite(local_x) || !std::isfinite(local_y))
        return result(LayerHitStatus::invalid_geometry, local);
    if (local_x < 0 || local_y < 0 || local_x >= static_cast<float>(geometry.width)
        || local_y >= static_cast<float>(geometry.height))
        return result(LayerHitStatus::outside_layer, local);
    const float source_x = local_x + static_cast<float>(geometry.source_offset.x);
    const float source_y = local_y + static_cast<float>(geometry.source_offset.y);
    if (!std::isfinite(source_x) || !std::isfinite(source_y))
        return result(LayerHitStatus::invalid_geometry, local);

    // Truncate before negative/bounds rejection: e.g. -0.25 becomes integer zero.
    const double pixel_x = std::trunc(source_x), pixel_y = std::trunc(source_y);
    if (pixel_x < std::numeric_limits<std::int32_t>::min()
        || pixel_x > std::numeric_limits<std::int32_t>::max()
        || pixel_y < std::numeric_limits<std::int32_t>::min()
        || pixel_y > std::numeric_limits<std::int32_t>::max())
        return result(LayerHitStatus::invalid_geometry, local);
    LayerHitResult answer{LayerHitStatus::outside_surface, local,
                          LayerHitPixel{static_cast<std::int32_t>(pixel_x),
                                        static_cast<std::int32_t>(pixel_y)}, std::nullopt};
    if (pixel_x < 0 || pixel_y < 0 || pixel_x >= surface_width || pixel_y >= surface_height)
        return answer;
    if (threshold == 0) {
        answer.status = LayerHitStatus::hit;
        return answer;
    }
    if (rgba) {
        const auto offset = (std::size_t(answer.pixel->y) * surface_width
                             + std::size_t(answer.pixel->x)) * 4;
        answer.raw_alpha = rgba->pixels[offset + 3];
    } else if (filled_alpha) answer.raw_alpha = *filled_alpha;
    else {
        answer.status = LayerHitStatus::unavailable_alpha;
        return answer;
    }
    answer.status = std::uint32_t(*answer.raw_alpha) >= threshold
        ? LayerHitStatus::hit : LayerHitStatus::below_threshold;
    return answer;
}
} // namespace
LayerHitResult test_layer_hit(RawLayerPoint raw, const LayerHitGeometry& geometry,
                             const RgbaImage* surface, std::uint32_t threshold,
                             LayerHitLimits limits) noexcept {
    if (!surface) return result(LayerHitStatus::no_surface);
    return query(raw, geometry, surface->width, surface->height, surface, std::nullopt, threshold, limits);
}
LayerHitResult test_filled_layer_hit(RawLayerPoint raw, const LayerHitGeometry& geometry,
                                    FilledHitSource source, std::uint32_t threshold,
                                    LayerHitLimits limits) noexcept {
    return query(raw, geometry, source.width, source.height, nullptr,
                 source.filled_source_alpha, threshold, limits);
}
} // namespace selenis
