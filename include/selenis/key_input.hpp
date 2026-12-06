// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/contracts.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <set>
#include <thread>
#include <vector>

namespace selenis {
struct KeyInputLimits {
    std::size_t per_key_states = 64;
    std::size_t total_states = 4096;
};

// Pure query mapping; state 3 is recognized, but this component never generates repeat.
KeyState key_state_from_raw(std::int32_t key, std::uint32_t raw_state);

enum class KeyIngressKind { press, push, cancel };
struct KeyIngress {
    KeyIngressKind kind = KeyIngressKind::press;
    std::int32_t key = 0;
    bool pressed = false;
};

// Serial per-key ingress. Overrides, key-1 fallback and Host selection belong to the caller.
class KeyInputQueue final {
public:
    static constexpr std::size_t key_count = 256;
    static constexpr std::size_t maximum_per_key_states = 256;
    static constexpr std::size_t maximum_total_states = key_count * maximum_per_key_states;

    explicit KeyInputQueue(KeyInputLimits limits = {});
    KeyInputQueue(const KeyInputQueue&) = delete;
    KeyInputQueue& operator=(const KeyInputQueue&) = delete;
    KeyInputQueue(KeyInputQueue&&) = delete;
    KeyInputQueue& operator=(KeyInputQueue&&) = delete;

    // True means accepted in-range, including an ordinary no-op. Invalid keys return false.
    bool report_press(std::int32_t key, bool pressed);
    bool report_push(std::int32_t key);
    bool cancel_press(std::int32_t key);
    // One producer transition can affect several keys. Admission is atomic.
    // Invalid keys are ignored as with the individual ingress methods.
    void report_batch(const KeyIngress* operations, std::size_t count);
    void advance();

    // Replaces the release-decide set; it does not rewrite queued/current states.
    // The original default set is retained until explicitly replaced.
    void set_touch_keys(const std::set<std::int32_t>& keys);
    const std::set<std::int32_t>& touch_keys() const;
    bool touch_keys_released() const;

    bool owns(std::int32_t key) const;
    bool physical_down(std::int32_t key) const;
    std::uint32_t raw_state(std::int32_t key) const;
    KeyState state(std::int32_t key) const;
    bool query(std::int32_t key, KeyQuery query) const;
    std::size_t pending(std::int32_t key) const;
    std::size_t total_pending() const;
    KeyInputLimits limits() const;

private:
    struct Entry {
        std::vector<std::uint8_t> pending;
        std::uint8_t current = 0;
        bool owned = false;
        bool physical = false;
    };
    void require_owner() const;
    std::thread::id owner_;
    KeyInputLimits limits_;
    std::array<Entry, key_count> entries_{};
    std::set<std::int32_t> touch_keys_{138, 139, 140, 143, 151, 152, 153, 154};
    std::size_t total_pending_ = 0;
};
}
