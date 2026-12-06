// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/key_input.hpp"
#include <algorithm>
#include <optional>
#include <stdexcept>

namespace selenis {
namespace {
bool valid_key(std::int32_t key) noexcept {
    return key >= 0 && key < static_cast<std::int32_t>(KeyInputQueue::key_count);
}
bool touch_key(std::int32_t key) noexcept {
    switch (key) {
    case 138: case 139: case 140: case 143:
    case 151: case 152: case 153: case 154: return true;
    default: return false;
    }
}
}

KeyState key_state_from_raw(std::int32_t key, std::uint32_t raw) {
    if (!valid_key(key)) return {};
    if (raw > 4) throw std::out_of_range("key input raw state exceeds 0..4");
    const bool down_edge = raw == 1;
    const bool up_edge = raw == 4;
    return {raw == 1 || raw == 3, raw >= 1 && raw <= 3,
            down_edge, up_edge, touch_key(key) ? up_edge : down_edge};
}

KeyInputQueue::KeyInputQueue(KeyInputLimits limits)
    : owner_(std::this_thread::get_id()), limits_(limits) {
    if (!limits.per_key_states || limits.per_key_states > maximum_per_key_states
        || !limits.total_states || limits.total_states > maximum_total_states)
        throw std::invalid_argument("key input needs bounded positive per-key and total budgets");
}

void KeyInputQueue::require_owner() const {
    if (std::this_thread::get_id() != owner_)
        throw std::logic_error("key input queue requires its construction thread");
}

bool KeyInputQueue::report_press(std::int32_t key, bool pressed) {
    require_owner();
    if (!valid_key(key)) return false;
    const KeyIngress operation{KeyIngressKind::press, key, pressed};
    report_batch(&operation, 1);
    return true;
}
bool KeyInputQueue::report_push(std::int32_t key) {
    require_owner();
    if (!valid_key(key)) return false;
    const KeyIngress operation{KeyIngressKind::push, key, false};
    report_batch(&operation, 1);
    return true;
}
bool KeyInputQueue::cancel_press(std::int32_t key) {
    require_owner();
    if (!valid_key(key)) return false;
    const KeyIngress operation{KeyIngressKind::cancel, key, false};
    report_batch(&operation, 1);
    return true;
}
void KeyInputQueue::report_batch(const KeyIngress* operations, std::size_t count) {
    require_owner();
    if ((!operations && count) || count > maximum_total_states)
        throw std::invalid_argument("invalid key ingress batch");
    std::array<std::optional<Entry>, key_count> staged;
    auto total = total_pending_;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& op = operations[i];
        if (!valid_key(op.key)) continue;
        const auto key = static_cast<std::size_t>(op.key);
        if (!staged[key]) staged[key] = entries_[key];
        auto& entry = *staged[key];
        const auto prior_size = entry.pending.size();
        const auto last = entry.pending.empty() ? entry.current : entry.pending.back();
        switch (op.kind) {
        case KeyIngressKind::press: {
            const std::uint8_t removed = op.pressed ? 0 : 2;
            entry.pending.erase(std::remove(entry.pending.begin(), entry.pending.end(), removed),
                                entry.pending.end());
            if (op.pressed && last != 2) {
                if (last != 1) entry.pending.push_back(1);
                entry.pending.push_back(2);
                entry.physical = true;
            } else if (!op.pressed && last != 0) {
                if (last != 4) entry.pending.push_back(4);
                entry.pending.push_back(0);
                entry.physical = false;
            }
            break;
        }
        case KeyIngressKind::push:
            entry.pending.erase(std::remove_if(entry.pending.begin(), entry.pending.end(),
                [](std::uint8_t state) { return state == 0 || state == 2; }), entry.pending.end());
            entry.pending.insert(entry.pending.end(), {1, 4, 0});
            break;
        case KeyIngressKind::cancel:
            entry.pending.assign(1, 0);
            entry.physical = false;
            break;
        default: throw std::invalid_argument("unknown key ingress operation");
        }
        const auto other = total - prior_size;
        if (entry.pending.size() > limits_.per_key_states
            || entry.pending.size() > limits_.total_states - other)
            throw std::length_error("key input queue budget exceeded");
        total = other + entry.pending.size();
        entry.owned = true;
    }
    for (std::size_t key = 0; key < key_count; ++key) {
        if (!staged[key]) continue;
        entries_[key].pending.swap(staged[key]->pending);
        entries_[key].physical = staged[key]->physical;
        entries_[key].owned = staged[key]->owned;
    }
    total_pending_ = total;
}

void KeyInputQueue::set_touch_keys(const std::set<std::int32_t>& keys) {
    require_owner();
    for (const auto key : keys)
        if (!valid_key(key)) throw std::invalid_argument("touch key is outside core range 0..255");
    auto staged = keys;
    touch_keys_.swap(staged);
}
const std::set<std::int32_t>& KeyInputQueue::touch_keys() const {
    require_owner();
    return touch_keys_;
}
bool KeyInputQueue::touch_keys_released() const {
    require_owner();
    for (const auto key : touch_keys_) {
        const auto& entry = entries_[static_cast<std::size_t>(key)];
        if (!entry.pending.empty() || entry.physical) return false;
    }
    return true;
}

void KeyInputQueue::advance() {
    require_owner();
    for (auto& entry : entries_) {
        if (entry.pending.empty()) continue;
        entry.current = entry.pending.front();
        entry.pending.erase(entry.pending.begin());
        --total_pending_;
    }
}

bool KeyInputQueue::owns(std::int32_t key) const {
    require_owner();
    return valid_key(key) && entries_[static_cast<std::size_t>(key)].owned;
}
bool KeyInputQueue::physical_down(std::int32_t key) const {
    require_owner();
    return valid_key(key) && entries_[static_cast<std::size_t>(key)].physical;
}
std::uint32_t KeyInputQueue::raw_state(std::int32_t key) const {
    require_owner();
    return valid_key(key) ? entries_[static_cast<std::size_t>(key)].current : 0;
}
KeyState KeyInputQueue::state(std::int32_t key) const {
    auto result = key_state_from_raw(key, raw_state(key));
    result.decide = touch_keys_.find(key) != touch_keys_.end() ? result.up_edge : result.down_edge;
    return result;
}
bool KeyInputQueue::query(std::int32_t key, KeyQuery query) const {
    const auto value = state(key);
    switch (query) {
    case KeyQuery::push: return value.push;
    case KeyQuery::down: return value.down;
    case KeyQuery::down_edge: return value.down_edge;
    case KeyQuery::up_edge: return value.up_edge;
    case KeyQuery::decide: return value.decide;
    }
    return false;
}
std::size_t KeyInputQueue::pending(std::int32_t key) const {
    require_owner();
    return valid_key(key) ? entries_[static_cast<std::size_t>(key)].pending.size() : 0;
}
std::size_t KeyInputQueue::total_pending() const {
    require_owner();
    return total_pending_;
}
KeyInputLimits KeyInputQueue::limits() const {
    require_owner();
    return limits_;
}
}
