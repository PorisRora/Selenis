// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

namespace selenis {
// An embedding adapter for one live Player and its Surface. The adapter owns
// neither scheduling nor the saved Display clock. render_surface() supplies
// target binding/clear/draw/restoration; this is not a model evaluator or a
// declaration of Runtime E-mote capability.
class EmoteDisplayBackend {
public:
    virtual ~EmoteDisplayBackend() = default;
    virtual void set_framebuffer_size(std::uint32_t width, std::uint32_t height) = 0;
    virtual std::uint32_t clock_ms() = 0;
    virtual void progress(float frame_step) = 0;
    virtual void render_surface() = 0;
};

// Per-Surface state, used synchronously by its owning thread. Copying this
// value copies only clock/policy, not a Player, Surface or Lua wrapper.
struct EmoteDisplayState {
    bool progress_enabled = true;
    std::uint32_t last_clock_ms = 0;

    // nullptr means no live Player: skip even size setup and clock sampling.
    // Backend failures propagate. Successful progress commits its clock before
    // rendering, so a subsequent render failure does not roll that clock back.
    void display(EmoteDisplayBackend* backend, std::uint32_t width, std::uint32_t height);
};
} // namespace selenis
