// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/logging.hpp"
#include <stdexcept>

namespace selenis {
bool LogOptions::accepts(std::int32_t level) const noexcept {
    return enabled && level >= 0 && level <= 3 && level <= maximum_level;
}
std::string log_c_string(std::string_view value) {
    if (value.size() > maximum_log_data_bytes)
        throw std::length_error("log data exceeds project 16 KiB limit");
    return std::string(value.substr(0, value.find('\0')));
}
std::string debug_log_prefix(std::string_view source, std::int32_t line) {
    if (source.size() > 1024 || source.find('\0') != source.npos)
        throw std::invalid_argument("debug log source exceeds project bounds");
    if (source.empty() || source.front() != '@') return "Lua: ";
    return std::string(source.substr(1)) + "(" + std::to_string(line) + "): ";
}
void LogBuffer::append(const LogEntry& entry) {
    if (entry.level < 0 || entry.level > 3 || entry.message.size() > 32 * 1024)
        throw std::invalid_argument("log entry exceeds project level/record bounds");
    if (entries_.size() >= maximum_entries || entry.message.size() > maximum_bytes - bytes_) {
        ++dropped_; return;
    }
    entries_.push_back(entry); bytes_ += entry.message.size();
}
void LogBuffer::clear() noexcept { entries_.clear(); bytes_ = 0; dropped_ = 0; }
}
