// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/emote_backend.hpp"
#include <algorithm>
#include <limits>

namespace selenis {
namespace {
static_assert(std::numeric_limits<float>::is_iec559 &&
              std::numeric_limits<float>::digits == 24,
              "E-mote Display requires IEEE binary32");
// Exact binary32 0x3d75c28f. Bound elapsed milliseconds before conversion;
// keep the observed single-precision multiply, with no double intermediate.
constexpr float frames_per_ms = 0x1.eb851ep-5f;
}
void EmoteDisplayState::display(EmoteDisplayBackend* backend,
                               std::uint32_t width, std::uint32_t height) {
    if (!backend) return;
    backend->set_framebuffer_size(width, height);
    if (progress_enabled) {
        const auto now = backend->clock_ms();
        float step = 0.0f;
        if (last_clock_ms != 0) {
            const auto elapsed = static_cast<std::uint32_t>(now - last_clock_ms);
            step = static_cast<float>(std::min(elapsed, std::uint32_t{1000})) * frames_per_ms;
        }
        backend->progress(step);
        last_clock_ms = now;
    }
    backend->render_surface();
}
} // namespace selenis
