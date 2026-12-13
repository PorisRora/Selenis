// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <exception>
#include <string_view>

namespace selenis::detail {
// A rejected update leaves the previously admitted node in place. The next
// pass must retry, but a persistent failure should not log on every frame.
class MessageEnvelopeRefresh {
    bool reported_ = false;
    bool failed_ = false;
public:
    void begin_pass() noexcept { failed_ = false; }
    template<class Update, class Report>
    void update(Update&& apply, Report&& report) noexcept {
        static_assert(noexcept(report(std::string_view{})));
        try {
            apply();
            return;
        } catch (const std::exception& error) {
            if (!reported_) report(std::string_view(error.what()).substr(0, 256));
        } catch (...) {
            if (!reported_) report(std::string_view("unknown scene update failure"));
        }
        reported_ = failed_ = true;
    }
    void end_pass() noexcept { if (!failed_) reported_ = false; }
};
} // namespace selenis::detail
