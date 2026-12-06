// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/render_types.hpp"

namespace selenis {
// A retained display capture owns these premultiplied bytes even though it
// uses the RgbaImage container. The produced thumbnails always use straight RGBA.
RgbaImage scale_associated_capture(const RgbaImage&, float anchor_x, float anchor_y,
                                   unsigned width, unsigned height, RenderLimits = {});
RgbaImage scale_associated_cpu_surface_linear(const RgbaImage&, FloatRect,
                                              unsigned width, unsigned height, RenderLimits);
}

