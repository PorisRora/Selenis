// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

namespace selenis {
// Logical layout values from the actual selected message page. These are
// independent of glyph ink, display transforms and the container bounds.
struct TextLogicalMetrics {
    float width = 0, height = 0, line_width = 0;
    std::uint32_t indent_depth = 0;
};
} // namespace selenis
