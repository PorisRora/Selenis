// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <string_view>

namespace selenis {
enum class LogOrigin { debug, host };
struct LogEntry {
    std::int32_t level = 0;
    std::string message;
    LogOrigin origin = LogOrigin::host;
};
struct LogOptions {
    // Explicit embedding defaults, not recovered official startup options.
    bool enabled = true;
    std::int32_t maximum_level = 3;
    bool accepts(std::int32_t level) const noexcept;
};
constexpr std::size_t maximum_log_data_bytes = 16 * 1024;
std::string log_c_string(std::string_view value);
std::string debug_log_prefix(std::string_view source, std::int32_t line);
class LogBuffer {
public:
    static constexpr std::size_t maximum_entries = 128;
    static constexpr std::size_t maximum_bytes = 1024 * 1024;
    void append(const LogEntry& entry);
    const std::deque<LogEntry>& entries() const noexcept { return entries_; }
    std::size_t dropped() const noexcept { return dropped_; }
    void clear() noexcept;
private:
    std::deque<LogEntry> entries_;
    std::size_t bytes_ = 0, dropped_ = 0;
};
}
