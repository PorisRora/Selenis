// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "render_types.hpp"
#include <cmath>
#include <stdexcept>

namespace selenis {

// Logical stage units and physical surface pixels share this projection.
// Anchors belong to the physical surface and may be negative with SideCut.
struct StageViewport {
    unsigned stage_width, stage_height, surface_width, surface_height;
    float scale, input_ratio, anchor_x, anchor_y;

    FloatRect bounds() const noexcept {
        return {anchor_x, anchor_y, static_cast<float>(stage_width) * scale,
                static_cast<float>(stage_height) * scale};
    }
    bool identity() const noexcept {
        return stage_width == surface_width && stage_height == surface_height
            && scale == 1 && anchor_x == 0 && anchor_y == 0;
    }
};

inline StageViewport stage_viewport(unsigned stage_width, unsigned stage_height,
                                    unsigned surface_width, unsigned surface_height,
                                    bool side_cut = false) {
    if (!stage_width || !stage_height || !surface_width || !surface_height)
        throw std::invalid_argument("Stage viewport requires positive dimensions");
    const auto sw = static_cast<float>(stage_width), sh = static_cast<float>(stage_height);
    const auto w = static_cast<float>(surface_width), h = static_cast<float>(surface_height);
    const auto sx = w / sw, sy = h / sh;
    // Rev3294 SetupScale chooses the fitting axis, or the covering axis
    // with SideCut. The selected axis has zero anchor and its own ratio.
    const bool use_width = side_cut ? sx > sy : sx < sy;
    const auto scale = use_width ? sx : sy;
    return {stage_width, stage_height, surface_width, surface_height, scale,
            use_width ? sw / w : sh / h,
            use_width ? 0.0f : 0.5f * std::fma(-sw, scale, w),
            use_width ? 0.5f * std::fma(-sh, scale, h) : 0.0f};
}

struct StageFrameCapture {
    PixelFrame frame;
    float anchor_x = 0, anchor_y = 0;
};

} // namespace selenis
