// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include "contracts.hpp"
#include "render_types.hpp"
#include <string_view>

namespace selenis {

struct LayerTransformState {
    Point position;
    Point anchor;
    Point scale{1, 1};
    float rotation_degrees = 0;
    bool reverse_x = false, reverse_y = false;
};

bool layer_transform_field(std::string_view field) noexcept;
// Bounded float32 setter normalization: subtract trunc(int(value)/360)*360.
float normalize_layer_rotation(double value);
// Logical zero/negative factors are retained but do not execute or display.
bool layer_transform_active(const LayerTransformState& state) noexcept;
// Exact ordinary lyprop creation leftovers, not a whitelist for arbitrary keys.
bool layer_ignored_creation_field(std::string_view field) noexcept;

// Extracts only transform fields. The caller validates the complete property
// table and target, stages other owners, then publishes the returned value.
// Absent axes retain their values. Errors leave current and tag unchanged.
LayerTransformState prepare_layer_transform(const ScriptTag& tag,
                                           const LayerTransformState& current);

// T(position + anchor) * R(degrees) * signed S * T(-anchor).
// Reverse negates that axis after positive scale, before subtracting anchor;
// it does not move position or add an image-size compensation.
// Float-converts inputs; rejects invalid state, affine entries beyond 1e6,
// Nonpositive scales return an inert finite matrix. Positive active transforms
// retain the finite determinant and representable A6 hit-inverse admission.
Affine2D compose_layer_transform(const LayerTransformState& state);

} // namespace selenis
