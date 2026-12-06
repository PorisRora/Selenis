// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/file_timestamp.hpp"
#include <ctime>
#include <limits>
#include <stdexcept>

namespace selenis {
FileTimestamp file_timestamp_local(std::int64_t seconds) {
    if constexpr (std::numeric_limits<std::time_t>::is_signed) {
        if (seconds < static_cast<std::int64_t>(std::numeric_limits<std::time_t>::min())
            || seconds > static_cast<std::int64_t>(std::numeric_limits<std::time_t>::max()))
            throw std::out_of_range("file timestamp exceeds host calendar range");
    } else {
        if (seconds < 0 || static_cast<std::uint64_t>(seconds) > std::numeric_limits<std::time_t>::max())
            throw std::out_of_range("file timestamp exceeds host calendar range");
    }
    const auto value = static_cast<std::time_t>(seconds);
    std::tm parts{};
#ifdef _WIN32
    if (localtime_s(&parts, &value) != 0) throw std::runtime_error("file timestamp local calendar conversion failed");
#else
    if (!localtime_r(&value, &parts)) throw std::runtime_error("file timestamp local calendar conversion failed");
#endif
    if (parts.tm_year > std::numeric_limits<std::int32_t>::max() - 1900)
        throw std::out_of_range("file calendar year exceeds int32");
    return {seconds, static_cast<std::int32_t>(parts.tm_year + 1900),
            static_cast<std::int32_t>(parts.tm_mon + 1), static_cast<std::int32_t>(parts.tm_mday),
            static_cast<std::int32_t>(parts.tm_hour), static_cast<std::int32_t>(parts.tm_min),
            static_cast<std::int32_t>(parts.tm_sec)};
}
namespace {
std::string decimal(std::int32_t value, bool two_digits) {
    auto result = std::to_string(value);
    if (two_digits && value >= 0 && value < 10) result.insert(result.begin(), '0');
    return result;
}
}
std::optional<std::string> format_file_timestamp(const FileTimestamp& time, std::string_view format,
                                                EngineCharset charset, EncodingLimits limits) {
    if (time.unix_seconds == 0) return std::nullopt;
    if (time.month < 1 || time.month > 12 || time.day < 1 || time.day > 31
        || time.hour < 0 || time.hour > 23 || time.minute < 0 || time.minute > 59
        || time.second < 0 || time.second > 60)
        throw std::invalid_argument("file timestamp calendar fields are invalid");
    if (format.empty()) format = "yyyy/MM/dd hh:mm:ss";
    if (format.size() > limits.max_source_bytes) throw std::length_error("file timestamp format exceeds budget");
    auto result = std::string(format);
    struct Field { std::string_view long_token, short_token; std::int32_t long_value, short_value; bool short_padding; };
    const Field fields[] = {
        {"yyyy", "yy", time.year, time.year % 100, true},
        {"MM", "M", time.month, time.month, false},
        {"dd", "d", time.day, time.day, false},
        {"hh", "h", time.hour, time.hour, false},
        {"mm", "m", time.minute, time.minute, false},
        {"ss", "s", time.second, time.second, false}};
    for (const auto& field : fields) {
        const bool longer = result.find(field.long_token) != result.npos;
        const auto token = longer ? field.long_token : field.short_token;
        const auto value = longer ? field.long_value : field.short_value;
        result = engine_replace_string(charset, result, token,
            decimal(value, longer ? field.long_token != "yyyy" : field.short_padding), limits);
    }
    return result;
}
std::int32_t update_file_time_variable(VariableStore& variables, std::string_view name,
    std::string_view file, std::string_view format, EngineCharset charset, const FileTimestampQuery& query) {
    if (!query) throw std::logic_error("file_update_time requires an explicit timestamp query");
    const auto stamp = query(file);
    if (!stamp) return 1;
    auto value = format_file_timestamp(*stamp, format, charset);
    if (!value) return 1;
    VariableState incoming;
    incoming.entries.emplace(std::string(name), std::move(*value));
    variables.merge_main_text(incoming);
    return 0;
}
}
