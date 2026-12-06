// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/font_cache.hpp"

namespace selenis::detail {
// Used both when admitting retained glyphs and when producing a drawable.
Affine2D validated_glyph_placement(const FontGlyph&, Point, Color, Sampling);
}
