// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/contracts.hpp"
#include "selenis/dialog_commands.hpp"
#include "selenis/stage_viewport.hpp"
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace selenis {
using WindowFrameSource = std::function<std::optional<StageFrameCapture>(RenderLimits)>;
struct WindowCallbacks {
    std::function<void(unsigned)> tick;
    std::function<void(unsigned, bool)> key;
    std::function<void(std::optional<Point>, KeyState)> primary_mouse;
    std::function<void()> cancel_input;
    std::function<std::optional<PixelFrame>()> render;
    std::function<bool(void*, const StageViewport&)> render_and_present;
    std::function<void()> presented;
    WindowFrameSource capture_gpu_frame;
    std::function<void(WindowFrameSource)> set_capture_source;
    std::function<std::optional<DialogModalRequest>()> dialog;
    std::function<void(DialogModalToken, bool, std::string)> complete_dialog;
    std::function<std::string()> first_error;
    std::function<void(std::string)> fail;
    std::function<void()> shutdown;
};
int run_win32_window(unsigned width, unsigned height, bool side_cut,
                     std::string_view entry, WindowCallbacks callbacks);
}
