// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/contracts.hpp"
#include "selenis/stage_viewport.hpp"
#include <algorithm>
#include <cstdint>
#include <optional>

namespace selenis::window_input {
inline constexpr std::int32_t primary_mouse_key = 1;
inline constexpr unsigned physical_control_key = 17;
inline constexpr unsigned touch_hold_key = 140;
struct Rect { int x = 0, y = 0, width = 0, height = 0; };
struct Position {
    double x = 0, y = 0;
    bool inside = false;
    int raw_x = 0, raw_y = 0;
};
inline Rect pixel_bounds(const StageViewport& viewport) {
    const auto bounds = viewport.bounds();
    const auto round_edge = [](double edge) { return static_cast<int>(std::floor(edge + 0.5)); };
    const auto x = round_edge(bounds.x), y = round_edge(bounds.y);
    return {x, y, std::max(1, round_edge(bounds.x + bounds.width) - x),
                 std::max(1, round_edge(bounds.y + bounds.height) - y)};
}
inline Position stage_point(const StageViewport& viewport, int x, int y) {
    const double px = (static_cast<float>(x) - viewport.anchor_x) * viewport.input_ratio;
    const double py = (static_cast<float>(y) - viewport.anchor_y) * viewport.input_ratio;
    const bool inside = x >= 0 && y >= 0 && static_cast<unsigned>(x) < viewport.surface_width
        && static_cast<unsigned>(y) < viewport.surface_height
        && px >= 0 && py >= 0 && px < viewport.stage_width && py < viewport.stage_height;
    return {px, py, inside, x, y};
}
inline KeyState primary_button_state(bool down, bool previously_down, bool inside_stage) noexcept {
    if (!inside_stage) return {};
    const bool pressed = down && !previously_down;
    return {.push = pressed, .down = down, .down_edge = pressed,
            .up_edge = !down && previously_down, .decide = pressed};
}
inline std::optional<unsigned> key_code(unsigned key) {
    if ((key >= 0x30 && key <= 0x39) || (key >= 0x41 && key <= 0x5a)) return key;
    if (key >= 0x60 && key <= 0x69) return key - 0x60 + 0x30;
    if (key == 0x11 || key == 0xa2 || key == 0xa3) return physical_control_key;
    if (key == 0x08 || key == 0x0d || key == 0x1b || key == 0x20
        || (key >= 0x25 && key <= 0x28)) return key;
    return std::nullopt;
}
}
