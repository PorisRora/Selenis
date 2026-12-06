// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/gles_renderer.hpp"
namespace selenis::android_player {
struct SubmittedWindow {
    std::weak_ptr<const void> context;
    std::uint64_t sequence = 0;
};
#if defined(__GNUC__) && !defined(_WIN32)
#define SELENIS_WINDOW_LOCAL __attribute__((visibility("hidden")))
#else
#define SELENIS_WINDOW_LOCAL
#endif
struct WindowOutputAccess {
    SELENIS_WINDOW_LOCAL static bool owns(const GlesRenderer&, const RgbaImage&) noexcept;
    SELENIS_WINDOW_LOCAL static SubmittedWindow submitted(const GlesRenderer&) noexcept;
    SELENIS_WINDOW_LOCAL static bool retained(const GlesRenderer&, const SubmittedWindow&, const void*, const StageViewport&);
};
#undef SELENIS_WINDOW_LOCAL
}
