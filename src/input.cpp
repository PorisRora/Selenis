// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/input.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace selenis {
namespace {
constexpr double coordinate_limit = 1000000.0;
constexpr std::int32_t hold_key = 0x8f;
constexpr std::size_t prior_sample_limit = 99;
void validate_point(Point p) {
    if (!std::isfinite(p.x) || !std::isfinite(p.y)
        || std::abs(p.x) > coordinate_limit || std::abs(p.y) > coordinate_limit)
        throw std::invalid_argument("touch coordinates must be finite and within +/-1000000");
}
void report_push(InputSnapshot& input, std::int32_t key) {
    input.keys[key] = KeyState{true, false, false, false, false};
}
std::int32_t flick_key(Point delta) {
    if (std::abs(delta.x) > std::abs(delta.y))
        return delta.x > 0 ? 0x98 : 0x9a;
    return delta.y > 0 ? 0x99 : 0x97;
}
Point quantize_point(Point p) noexcept {
    return {static_cast<double>(static_cast<std::int32_t>(p.x)),
            static_cast<double>(static_cast<std::int32_t>(p.y))};
}
RawLayerPoint raw_point(Point p) noexcept {
    return {static_cast<std::int32_t>(p.x), static_cast<std::int32_t>(p.y)};
}
}

InputController::InputController(std::size_t max_touches, std::size_t max_history_points)
    : max_touches_(max_touches), max_history_points_(max_history_points) {
    if (!max_touches_ || max_touches_ > static_cast<std::size_t>(
            std::numeric_limits<std::int32_t>::max()) || !max_history_points_)
        throw std::invalid_argument("input budgets need positive history and int32 touch capacity");
}
const InputSettings& InputController::settings() const noexcept { return settings_; }
void InputController::set_multi_touch_limit(std::int32_t value) noexcept {
    settings_.multi_touch_limit = value;
}
void InputController::set_use_touch_hold(bool value) noexcept {
    settings_.use_touch_hold = value;
}
void InputController::set_flick_sensitivity(std::int32_t value) noexcept {
    settings_.flick_sensitivity = value;
}
void InputController::bind_key_queue(KeyInputQueue& queue) {
    if (key_queue_ == &queue) return;
    if (key_queue_ || state_.owns_touches)
        throw std::logic_error("touch queue must be bound before touch ingress");
    key_queue_ = &queue;
}
void InputController::set_ratio(float ratio) {
    if (!std::isfinite(ratio)) throw std::invalid_argument("input ratio must be finite");
    ratio_ = ratio;
}
void InputController::set_anchor(Point anchor) {
    if (!std::isfinite(anchor.x) || !std::isfinite(anchor.y)
        || std::abs(anchor.x) > coordinate_limit || std::abs(anchor.y) > coordinate_limit)
        throw std::invalid_argument("input anchor exceeds coordinate bounds");
    anchor_x_ = static_cast<float>(anchor.x);
    anchor_y_ = static_cast<float>(anchor.y);
}
void InputController::project_pointer(State& next, RawLayerPoint raw) const noexcept {
    next.input.raw_mouse = raw;
    const float x = static_cast<float>(raw.x) - anchor_x_;
    const float y = static_cast<float>(raw.y) - anchor_y_;
    next.input.mouse = {static_cast<float>(x * ratio_), static_cast<float>(y * ratio_)};
    next.owns_pointer = true;
}
void InputController::report_mouse_position(RawLayerPoint raw) {
    State next = state_;
    next.plain_tap = false;
    next.invalid_pointer = false;
    project_pointer(next, raw);
    if (next.input.touches.empty()) next.pointer_phase = State::PointerPhase::idle;
    if (!std::isfinite(next.input.mouse.x) || !std::isfinite(next.input.mouse.y))
        throw std::invalid_argument("projected input coordinates overflow float32");
    publish(std::move(next));
}
void InputController::route_touch(State& next, std::int32_t count) {
    if (!key_queue_ || touch_suppressed_) return;
    std::array<KeyIngress, 3> reports;
    for (std::size_t i = 0; i < reports.size(); ++i) {
        const auto key = 138 + static_cast<std::int32_t>(i);
        reports[i] = {count == static_cast<std::int32_t>(i + 1)
            ? KeyIngressKind::press : KeyIngressKind::cancel, key, true};
    }
    project_pointer(next, count == 1 ? raw_point(next.input.touches.begin()->second)
                                     : RawLayerPoint{-1, -1});
    if (!std::isfinite(next.input.mouse.x) || !std::isfinite(next.input.mouse.y))
        throw std::invalid_argument("projected touch coordinates overflow float32");
    key_queue_->report_batch(reports.data(), reports.size());
}
void InputController::route_gesture(std::int32_t key) {
    if (!key_queue_ || touch_suppressed_) return;
    const std::array<KeyIngress, 3> reports{{{KeyIngressKind::push, key, false},
        {KeyIngressKind::cancel, 138, false}, {KeyIngressKind::cancel, 139, false}}};
    key_queue_->report_batch(reports.data(), key == hold_key ? 2 : reports.size());
}
#if defined(__ANDROID__)
__attribute__((visibility("hidden")))
#endif
void InputController::finish_deferred_clear() noexcept {
    if (state_.pointer_phase != State::PointerPhase::release_clear) return;
    state_.input.mouse = {-1, -1};
    state_.input.raw_mouse = {-1, -1};
    state_.invalid_pointer = true;
    state_.plain_tap = false;
    state_.pointer_phase = State::PointerPhase::idle;
}
void InputController::after_key_advance() { after_key_advance(false); }
#if defined(__ANDROID__)
__attribute__((visibility("hidden")))
#endif
void InputController::after_key_advance(bool hold_clear) {
    if (!key_queue_) return;
    using Phase = State::PointerPhase;
    if (state_.pointer_phase == Phase::release_clear) {
        if (hold_clear && state_.plain_tap) state_.plain_tap = false;
        else finish_deferred_clear();
    } else if (state_.pointer_phase == Phase::release_wait && key_queue_->touch_keys_released()) {
        state_.pointer_phase = Phase::release_clear;
    }
}
void InputController::validate_time(std::uint64_t ms) const {
    if (state_.has_time && ms < state_.last_ms)
        throw std::invalid_argument("touch timestamps must be globally nondecreasing");
}
void InputController::publish(State&& next) noexcept {
    static_assert(std::is_nothrow_move_assignable<State>::value,
        "input publication must not allocate or throw");
    state_ = std::move(next);
}
bool InputController::touches_began(std::int32_t id, Point p, std::uint64_t ms) {
    validate_time(ms);
    validate_point(p);
    if (state_.touches.find(id) != state_.touches.end())
        throw std::invalid_argument("duplicate live touch ID");
    if (key_queue_) p = quantize_point(p);
    const bool accepted = settings_.multi_touch_limit < 0 || (key_queue_
        ? state_.gesture_count < settings_.multi_touch_limit
        : state_.touches.size() < static_cast<std::size_t>(settings_.multi_touch_limit));
    if (accepted && state_.touches.size() >= max_touches_)
        throw std::length_error("live touch budget exceeded");
    State next = state_;
    next.owns_touches = true;
    next.has_time = true;
    next.last_ms = ms;
    next.plain_tap = accepted && next.touches.empty() && !touch_suppressed_;
    next.invalid_pointer = !next.plain_tap;
    if (accepted) {
        if (next.touches.empty()) {
            next.single_gesture = true;
            next.hold_latched = false;
            next.pointer_phase = State::PointerPhase::active;
        } else {
            next.single_gesture = false;
        }
        Touch touch;
        touch.origin = p;
        touch.began_ms = ms;
        next.touches.emplace(id, std::move(touch));
        next.input.touches.emplace(id, p);
        next.input.touch_count = static_cast<std::int32_t>(next.touches.size());
        if (key_queue_ && !next.hold_latched) {
            if (next.touches.size() == 1) {
                next.gesture_count = 1;
                route_touch(next, 1);
            } else if (ms - next.last_begin_ms < 500) {
                next.gesture_count = next.input.touch_count;
                route_touch(next, next.gesture_count);
            }
        }
        next.last_begin_ms = ms;
    }
    publish(std::move(next));
    return accepted;
}
void InputController::touches_moved(std::int32_t id, Point p, std::uint64_t ms) {
    validate_time(ms);
    validate_point(p);
    const auto found = state_.touches.find(id);
    // Native movement ignores an ID that has no live contact.
    if (found == state_.touches.end()) return;
    if (key_queue_) p = quantize_point(p);
    const bool grows = found->second.history.size() < prior_sample_limit;
    if (grows && state_.history_points >= max_history_points_)
        throw std::length_error("live touch history budget exceeded");
    State next = state_;
    auto& history = next.touches.at(id).history;
    const auto previous = next.input.touches.at(id);
    if (p.x != previous.x || p.y != previous.y) next.plain_tap = false;
    if (grows) {
        history.push_back(previous);
        ++next.history_points;
    } else {
        // Replace within the retained budget instead of allocating a 100th slot.
        std::move(history.begin() + 1, history.end(), history.begin());
        history.back() = previous;
    }
    next.input.touches.at(id) = p;
    next.has_time = true;
    next.last_ms = ms;
    if (key_queue_ && !touch_suppressed_ && !next.hold_latched && next.touches.size() == 1) {
        project_pointer(next, raw_point(p));
        if (!std::isfinite(next.input.mouse.x) || !std::isfinite(next.input.mouse.y))
            throw std::invalid_argument("projected touch coordinates overflow float32");
    }
    publish(std::move(next));
}
void InputController::touches_ended(std::int32_t id, Point p, std::uint64_t ms) {
    validate_time(ms);
    validate_point(p);
    const auto found = state_.touches.find(id);
    if (found == state_.touches.end() && key_queue_) return;
    if (found == state_.touches.end())
        throw std::invalid_argument("unknown live touch ID for release");
    State next = state_;
    const auto& touch = found->second;
    bool flicked = false;
    if ((key_queue_ ? next.gesture_count == 1 : next.single_gesture && next.touches.size() == 1)
        && !next.hold_latched
        && settings_.flick_sensitivity >= 0 && ms - touch.began_ms <= 500
        && !touch.history.empty() && touch.history.front().x >= 0
        && touch.history.front().y >= 0) {
        const auto current = state_.input.touches.at(id);
        const auto oldest = touch.history.front();
        const Point delta{current.x - oldest.x, current.y - oldest.y};
        if (std::max(std::abs(delta.x), std::abs(delta.y))
            > static_cast<double>(settings_.flick_sensitivity))
        {
            const auto key = flick_key(delta);
            if (key_queue_) route_gesture(key);
            else report_push(next.input, key);
            flicked = true;
        }
    }
    const bool released_at_origin = p.x == touch.origin.x && p.y == touch.origin.y;
    next.history_points -= touch.history.size();
    next.touches.erase(id);
    next.input.touches.erase(id);
    next.input.touch_count = static_cast<std::int32_t>(next.touches.size());
    if (next.touches.empty()) {
        next.plain_tap = next.plain_tap && next.single_gesture && !next.hold_latched
            && released_at_origin && !flicked && !touch_suppressed_ && ms - touch.began_ms <= 500;
        if (key_queue_ && !touch_suppressed_ && !next.hold_latched && !flicked
            && next.gesture_count >= 1 && next.gesture_count <= 3) {
            const KeyIngress release{KeyIngressKind::press, 137 + next.gesture_count, false};
            key_queue_->report_batch(&release, 1);
        }
        next.gesture_count = 0;
        next.pointer_phase = State::PointerPhase::release_wait;
        next.single_gesture = true;
        next.hold_latched = false;
    }
    next.has_time = true;
    next.last_ms = ms;
    publish(std::move(next));
}
void InputController::cancel_touches(std::uint64_t ms) {
    validate_time(ms);
    State next;
    next.owns_touches = true;
    next.invalid_pointer = true;
    next.has_time = true;
    next.last_ms = ms;
    if (key_queue_) {
        std::array<KeyIngress, KeyInputQueue::key_count> reports;
        std::size_t count = 0;
        for (const auto key : key_queue_->touch_keys())
            reports[count++] = {KeyIngressKind::cancel, key, false};
        next.input.mouse = {-1, -1};
        next.input.raw_mouse = {-1, -1};
        next.owns_pointer = true;
        key_queue_->report_batch(reports.data(), count);
    }
    publish(std::move(next));
}
void InputController::advance(std::uint64_t ms) {
    validate_time(ms);
    State next = state_;
    next.input.keys.clear();
    if (settings_.use_touch_hold && !next.hold_latched && !next.touches.empty()
        && (key_queue_ ? next.gesture_count == 1 : next.single_gesture && next.touches.size() == 1)) {
        const auto& touch = next.touches.begin()->second;
        if (ms - touch.began_ms >= 1001) {
            bool stationary = true;
            for (const auto p : touch.history) {
                if (std::abs(p.x - touch.origin.x) > 10
                    || std::abs(p.y - touch.origin.y) > 10) {
                    stationary = false;
                    break;
                }
            }
            if (stationary) {
                if (key_queue_) route_gesture(hold_key);
                else report_push(next.input, hold_key);
                next.gesture_count = 0;
                next.plain_tap = false;
                next.hold_latched = true;
            }
        }
    }
    next.has_time = true;
    next.last_ms = ms;
    publish(std::move(next));
}
const InputSnapshot& InputController::input() const noexcept { return state_.input; }
bool InputController::owns_touches() const noexcept { return state_.owns_touches; }
bool InputController::query_generated(std::int32_t key, KeyQuery query) const noexcept {
    return query_key(state_.input, key, query);
}
}
