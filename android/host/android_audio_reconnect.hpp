// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <chrono>

class AndroidAudioReconnect {
public:
    using Clock = std::chrono::steady_clock;

    void foreground(bool enabled) noexcept {
        if (enabled_ == enabled) return;
        enabled_ = enabled;
        delay_ = minimum;
        next_attempt_ = Clock::time_point::min();
    }

    bool begin_attempt(Clock::time_point now, bool running) noexcept {
        if (!enabled_) return false;
        if (running) {
            if (now - last_attempt_ >= std::chrono::seconds(2)) {
                delay_ = minimum;
                next_attempt_ = now;
            }
            return false;
        }
        if (now < next_attempt_) return false;
        last_attempt_ = now;
        next_attempt_ = now + delay_;
        delay_ = std::min(maximum, delay_ * 2);
        return true;
    }

private:
    static constexpr std::chrono::milliseconds minimum{250}, maximum{4000};
    bool enabled_ = false;
    std::chrono::milliseconds delay_ = minimum;
    Clock::time_point last_attempt_{}, next_attempt_ = Clock::time_point::min();
};

