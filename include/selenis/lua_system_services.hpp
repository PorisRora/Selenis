// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "save_data_path.hpp"
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

struct lua_State;

namespace selenis {
// Explicit Gregorian civil fields. The optional provider performs conversion,
// using the configured fixed offset; this module never changes TZ or locale.
struct LuaSystemCalendarTime {
    int year = 0, month = 0, day = 0;
    int hour = 12, minute = 0, second = 0;
    int utc_offset_seconds = 0;
};
// Optional explicit provider: pure proleptic Gregorian conversion to Unix
// seconds. Validates civil fields/offset/epoch bounds, with no rollover or DST.
// Installing the service never selects this helper as an implicit fallback.
std::optional<std::int64_t> lua_system_calendar_time_utc(const LuaSystemCalendarTime& civil) noexcept;
struct LuaSystemPlatformInfo {
    std::string host_platform;
    // Real host version in the embedding's documented numeric string format.
    // Absent on other platforms or when no verified provider is available.
    std::optional<std::string> windows_version;
};
struct LuaSystemFileResult {
    bool success = false;
    std::string message;
    int error_code = 0;
};
struct LuaSystemServicesOptions {
    // Unix seconds, not the script frame clock or a native engine revision.
    std::function<std::int64_t()> wall_time;
    // Seconds in a host-selected monotonic domain. Never aliases os.clock().
    std::function<double()> monotonic_time;
    std::function<std::optional<std::int64_t>(const LuaSystemCalendarTime&)> calendar_time;
    std::function<LuaSystemPlatformInfo()> platform_info;
    // Local dates use UTC plus this fixed offset, without daylight saving.
    // Zero defines both local and UTC as UTC. Supported interval: +/-14 hours.
    int local_utc_offset_seconds = 0;
    // Only an explicitly isolated store may back these callbacks. Keys use the
    // existing resource_key contract; no aliases, absolute paths or cwd fallback.
    std::function<LuaSystemFileResult(std::string_view)> remove;
    std::function<LuaSystemFileResult(std::string_view, std::string_view)> rename;
    std::optional<SaveDataPath> save_data_path;
};

// Project services, not a full OS library or a native platform identity.
class LuaSystemServices {
public:
    explicit LuaSystemServices(LuaSystemServicesOptions options = {});
    ~LuaSystemServices();
    LuaSystemServices(const LuaSystemServices&) = delete;
    LuaSystemServices& operator=(const LuaSystemServices&) = delete;
    LuaSystemServices(LuaSystemServices&&) = delete;
    LuaSystemServices& operator=(LuaSystemServices&&) = delete;

    // One installation on the construction thread; rejects an existing global
    // or registry._LOADED.os. Callbacks are synchronous, cannot reenter Lua or
    // this service, and must outlive it. Destroying either owner retires queries.
    void install(lua_State* state);
    // The same real provider can feed Runtime's separate system variables.
    LuaSystemPlatformInfo query_platform() const;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};
}
