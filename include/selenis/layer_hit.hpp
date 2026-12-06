// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/contracts.hpp"
#include "selenis/render_types.hpp"
#include <cstddef>
#include <cstdint>
#include <optional>

namespace selenis {
struct LayerHitGeometry {
    // Already composed stage -> zero-origin layer coordinates; caller owns cache.
    Affine2D inverse;
    double width = 0, height = 0;
    Point source_offset;
};
struct LayerHitLimits {
    unsigned max_surface_dimension = 8192;
    std::size_t max_rgba_bytes = 64 * 1024 * 1024;
};
struct FilledHitSource {
    unsigned width = 0, height = 0;
    // Preserved uniform Surface alpha, never current Scene tint/opacity.
    std::optional<std::uint8_t> filled_source_alpha;
};

enum class LayerHitStatus {
    hit, no_surface, outside_layer, outside_surface, below_threshold,
    unavailable_alpha, invalid_geometry, singular_transform, invalid_surface, invalid_limits
};
struct LayerHitPixel { std::int32_t x = 0, y = 0; };
struct LayerHitResult {
    LayerHitStatus status = LayerHitStatus::no_surface;
    Point local;
    std::optional<LayerHitPixel> pixel;
    std::optional<std::uint8_t> raw_alpha; // Absent when threshold == 0.
    // Classify errors before using this predicate; false alone is not a miss.
    bool hit() const noexcept { return status == LayerHitStatus::hit; }
};

// RawLayerPoint comes from contracts.hpp; float GetPosition is a separate input.
// Borrowed immutable pixels; no allocation, callback, IO or mutation.
LayerHitResult test_layer_hit(RawLayerPoint raw, const LayerHitGeometry& geometry,
                             const RgbaImage* surface, std::uint32_t threshold = 0,
                             LayerHitLimits limits = {}) noexcept;
LayerHitResult test_filled_layer_hit(RawLayerPoint raw, const LayerHitGeometry& geometry,
                                    FilledHitSource source, std::uint32_t threshold = 0,
                                    LayerHitLimits limits = {}) noexcept;

// Original affine utility, not a recovered native matrix implementation.
// Invalid/singular/unrepresentable inverses return nullopt: caller must reject.
std::optional<Affine2D> inverse_layer_hit_transform(const Affine2D& forward) noexcept;
} // namespace selenis
