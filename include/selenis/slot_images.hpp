// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/render_types.hpp"
#include <cstddef>
#include <string>

namespace selenis {
// Original Bridge thumbnail policy: nearest pixel-center sampling, with no
// aspect-ratio padding. Frame input is associated RGBA; output is straight
// RGBA, rounded when unassociating, and transparent RGB is canonical zero.
// Both source and result dimensions/storage must fit the explicit limits.
RgbaImage slot_thumbnail(const PixelFrame&, unsigned width, unsigned height, RenderLimits = {});
RgbaImage slot_thumbnail(const RgbaImage&, unsigned width, unsigned height, RenderLimits = {});
RgbaImage screenshot_image(const PixelFrame&, float anchor_x, float anchor_y,
    unsigned width, unsigned height, RenderLimits = {});
// Scale a screenshot that has already been converted to straight RGBA by
// slot_thumbnail at its original dimensions.
RgbaImage scale_captured_screenshot(const RgbaImage&, float anchor_x, float anchor_y,
    unsigned width, unsigned height, RenderLimits = {});

// Standard PNG RGBA8/filter0/zlib stored-deflate, without optional vendor
// encoder features. Literal straight RGBA bytes remain unchanged. The exact
// complete output size is checked before allocation; there is no filesystem,
// provider or separate full scanline/deflate allocation.
std::string encode_slot_png(const RgbaImage&, std::size_t max_bytes = 8 * 1024 * 1024);
} // namespace selenis
