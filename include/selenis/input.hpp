// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/contracts.hpp"
#include "selenis/key_input.hpp"
#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

namespace selenis {
struct InputSettings {
    std::int32_t multi_touch_limit = -1;
    bool use_touch_hold = false;
    std::int32_t flick_sensitivity = 40;
};
struct InputTransformSettings {
    float ratio = 1;
    Point anchor;
};

// Serial, synthetic touch ingress. Only advance/cancel clears generated push pulses.
class InputController final {
public:
    explicit InputController(std::size_t max_touches = 64,
        std::size_t max_history_points = 256);
    InputController(const InputController&) = delete;
    InputController& operator=(const InputController&) = delete;
    InputController(InputController&&) = delete;
    InputController& operator=(InputController&&) = delete;

    const InputSettings& settings() const noexcept;
    InputTransformSettings transform_settings() const noexcept {
        return {ratio_, {anchor_x_, anchor_y_}};
    }
    void set_multi_touch_limit(std::int32_t value) noexcept;
    void set_use_touch_hold(bool value) noexcept;
    void set_flick_sensitivity(std::int32_t value) noexcept;
    // Optional shared queue profile. Bind before the first touch ingress;
    // the queue must outlive this controller. Legacy unbound pulse callers remain valid.
    void bind_key_queue(KeyInputQueue& queue);
    bool has_key_queue() const noexcept { return key_queue_ != nullptr; }
    void set_ratio(float ratio);
    void set_anchor(Point anchor);
    void report_mouse_position(RawLayerPoint raw);
    bool owns_pointer() const noexcept { return state_.owns_pointer; }
    void set_touch_suppressed(bool suppressed) noexcept { touch_suppressed_ = suppressed; }
    // Invoke once, immediately after the shared queue's actual advance.
    // Release retains the representative point through queued key edges.
    // One-shot qualification is lost on any competing input or pointer invalidation.
    bool pending_tap_clear() const noexcept {
        return state_.plain_tap && state_.pointer_phase == State::PointerPhase::release_clear;
    }
    bool plain_tap() const noexcept { return state_.plain_tap; }
    void revoke_plain_tap() noexcept { state_.plain_tap = false; }
    bool pointer_invalidated() const noexcept { return state_.invalid_pointer; }
    void after_key_advance();
    void after_key_advance(bool hold_clear);
    void finish_deferred_clear() noexcept;
    bool touches_began(std::int32_t id, Point p, std::uint64_t ms);
    // Valid unknown IDs return without publishing input, history or time.
    void touches_moved(std::int32_t id, Point p, std::uint64_t ms);
    // Validates p but releases the last stored point; p is not a movement sample.
    void touches_ended(std::int32_t id, Point p, std::uint64_t ms);
    void cancel_touches(std::uint64_t ms);
    void drain_touches() { cancel_touches(state_.last_ms); }
    void advance(std::uint64_t ms);
    const InputSnapshot& input() const noexcept;
    bool owns_touches() const noexcept;
    bool query_generated(std::int32_t key, KeyQuery query) const noexcept;

private:
    struct Touch {
        Point origin;
        std::uint64_t began_ms = 0;
        std::vector<Point> history; // Empty at begin; at most 99 previous points.
    };
    struct State {
        std::map<std::int32_t, Touch> touches;
        InputSnapshot input;
        std::size_t history_points = 0;
        std::uint64_t last_ms = 0;
        bool has_time = false;
        bool owns_touches = false;
        bool single_gesture = true;
        bool hold_latched = false;
        bool owns_pointer = false;
        bool plain_tap = false;
        bool invalid_pointer = false;
        std::int32_t gesture_count = 0;
        std::uint64_t last_begin_ms = 0;
        enum class PointerPhase { idle, active, release_wait, release_clear };
        PointerPhase pointer_phase = PointerPhase::idle;
    };
    void validate_time(std::uint64_t ms) const;
    void publish(State&& next) noexcept;
    void project_pointer(State& next, RawLayerPoint raw) const noexcept;
    void route_touch(State& next, std::int32_t count);
    void route_gesture(std::int32_t key);
    InputSettings settings_;
    State state_;
    std::size_t max_touches_;
    std::size_t max_history_points_;
    KeyInputQueue* key_queue_ = nullptr;
    float ratio_ = 1, anchor_x_ = 0, anchor_y_ = 0;
    bool touch_suppressed_ = false;
};
}
