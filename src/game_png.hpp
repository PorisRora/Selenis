// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "selenis/images.hpp"

namespace selenis::detail {
RgbaImage decode_game_png(std::string_view bytes, ImageLimits limits);
}
