// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "encoding.hpp"
#include "variables.hpp"
#include <cstdint>
#include <functional>
#include <optional>

namespace selenis {
struct FileTimestamp {
    std::int64_t unix_seconds = 0;
    std::int32_t year = 1970;
    std::int32_t month = 1, day = 1, hour = 0, minute = 0, second = 0;
};
// Current-host local calendar conversion, using its configured timezone. It
// never changes TZ or substitutes the frame clock/wall clock for a timestamp.
FileTimestamp file_timestamp_local(std::int64_t unix_seconds);
using FileTimestampQuery = std::function<std::optional<FileTimestamp>(std::string_view)>;
std::optional<std::string> format_file_timestamp(const FileTimestamp& timestamp,
    std::string_view format = {}, EngineCharset charset = EngineCharset::utf8,
    EncodingLimits limits = {16 * 1024, 16 * 1024});
// Native zero timestamp is a no-write result, including real Unix epoch0.
// This selected leaf writes the MAIN Variant directly, without local routing
// or outer setter suppression/dirty notification. Returns0 on write,1 otherwise.
std::int32_t update_file_time_variable(VariableStore& variables, std::string_view name,
    std::string_view file, std::string_view format, EngineCharset charset,
    const FileTimestampQuery& query);
}
