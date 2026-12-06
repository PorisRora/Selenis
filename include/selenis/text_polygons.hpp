// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "contracts.hpp"
#include "render_types.hpp"
#include <array>
#include <optional>
#include <vector>

namespace selenis {
// Owned logical pixel endpoints, not a rendered quad or a union approximation.
// The last point repeats the first; reflected matrices retain their ordering.
struct TextPolygon { std::array<Point, 5> points; };
// Literal Left/Top/Right/Bottom request. Base display callers supply w-1/h-1.
TextPolygon make_text_polygon(float left, float top, float right, float bottom,
                              Affine2D transform = {});
TextPolygon transform_text_polygon(const TextPolygon& polygon, Affine2D transform);
void validate_text_polygon(const TextPolygon& polygon);
std::optional<FloatRect> text_polygon_envelope(const std::vector<TextPolygon>& polygons);
// Project bounded convex-ring query. Includes ordinary boundary points; no
// native exotic winding/degenerate polygon/union semantics are promised.
bool text_polygon_contains(const TextPolygon& polygon, Point point);
} // namespace selenis
