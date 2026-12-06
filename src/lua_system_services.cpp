// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/lua_system_services.hpp"
#include "selenis/resources.hpp"
extern "C" {
#include <lua.h>
#include <lauxlib.h>
#include <lualib.h>
}
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

namespace selenis {
namespace {
constexpr std::int64_t minimum_epoch = -62135596800LL; // Gregorian year 1.
constexpr std::int64_t maximum_epoch = 253402300799LL; // End of year 9999.
constexpr std::size_t maximum_format = 256, maximum_date_bytes = 8192;
// Stock Lua 5.1 date uses libc's static gmtime buffer. Serialize our private
// conversions, with no user finalizers or target-state calls inside this lock.
std::mutex date_mutex;
}
std::optional<std::int64_t> lua_system_calendar_time_utc(const LuaSystemCalendarTime& civil) noexcept {
    if (civil.year < 1 || civil.year > 9999 || civil.month < 1 || civil.month > 12
        || civil.day < 1 || civil.hour < 0 || civil.hour > 23 || civil.minute < 0 || civil.minute > 59
        || civil.second < 0 || civil.second > 59 || civil.utc_offset_seconds < -50400 || civil.utc_offset_seconds > 50400)
        return std::nullopt;
    const bool leap = civil.year % 4 == 0 && (civil.year % 100 != 0 || civil.year % 400 == 0);
    constexpr int month_days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    if (civil.day > month_days[civil.month - 1] + (civil.month == 2 && leap ? 1 : 0))
        return std::nullopt;
    constexpr int preceding_month_days[] = {0,31,59,90,120,151,181,212,243,273,304,334};
    const std::int64_t preceding_years = civil.year - 1;
    // Count completed Gregorian years, then completed months/days; 719162 is
    // the day ordinal of 1970-01-01 measured from 0001-01-01 (ordinal zero).
    const auto ordinal = 365 * preceding_years + preceding_years / 4 - preceding_years / 100 + preceding_years / 400
        + preceding_month_days[civil.month - 1] + (civil.month > 2 && leap ? 1 : 0) + civil.day - 1;
    const auto epoch = (ordinal - 719162) * 86400 + civil.hour * 3600 + civil.minute * 60 + civil.second
        - civil.utc_offset_seconds;
    if (epoch < minimum_epoch || epoch > maximum_epoch) return std::nullopt;
    return epoch;
}
struct LuaSystemServices::Impl {
    struct Owner { std::shared_ptr<Impl>* retained = nullptr; };
    enum class Method { time, date, difftime, monotonic, platform, capabilities,
                        remove, rename, execute, exit, getenv,
                        setlocale, tmpname, clock };
    LuaSystemServicesOptions options;
    std::thread::id thread = std::this_thread::get_id();
    lua_State* date_state = nullptr;
    lua_CFunction stock_date = nullptr;
    bool installed = false, retired = false, busy = false;
    std::optional<double> last_monotonic;
    char date_format[maximum_format + 2]{};
    std::int64_t date_epoch = 0;
    LuaSystemPlatformInfo platform_result;
    LuaSystemFileResult file_result;

    explicit Impl(LuaSystemServicesOptions incoming) : options(std::move(incoming)) {
        if (options.local_utc_offset_seconds < -14 * 3600 || options.local_utc_offset_seconds > 14 * 3600)
            throw std::invalid_argument("system services local UTC offset exceeds +/-14 hours");
        date_state = luaL_newstate();
        if (!date_state) throw std::bad_alloc();
        const int status = lua_cpcall(date_state, open_date, this);
        if (status) {
            char message[512]{};
            std::snprintf(message, sizeof(message), "%s", error_text(date_state, "private date initialization failed"));
            lua_close(date_state); date_state = nullptr;
            throw std::runtime_error(message);
        }
        lua_settop(date_state, 0);
    }
    ~Impl() { if (date_state) lua_close(date_state); }
    void check() const {
        if (thread != std::this_thread::get_id())
            throw std::logic_error("system services belong to their construction thread");
        if (retired) throw std::logic_error("system services owner is retired");
        if (busy) throw std::logic_error("system services callback reentry is unsupported");
    }
    void clear_results() noexcept {
        if (date_state) {
            lua_settop(date_state, 0);
            lua_pushnil(date_state); lua_rawseti(date_state, LUA_REGISTRYINDEX, 1);
        }
        platform_result = {};
        file_result = {};
    }
    void retire() noexcept { retired = true; options = {}; clear_results(); }
    template<int (*Function)(lua_State*)>
    static int safe(lua_State* state) noexcept {
        char message[512]{};
        try { return Function(state); }
        catch (const std::exception& error) {
            std::snprintf(message, sizeof(message), "Selenis system services: %s", error.what());
        }
        catch (...) {
            std::snprintf(message, sizeof(message), "Selenis system services: callback failed");
        }
        return luaL_error(state, "%s", message);
    }
    static const char* error_text(lua_State* state, const char* fallback) noexcept {
        // Error objects from target finalizers need not be strings. Do not
        // coerce a number here: conversion could allocate outside protection.
        return lua_type(state, -1) == LUA_TSTRING ? lua_tostring(state, -1) : fallback;
    }
    static Impl& owner(lua_State* state) {
        auto* retained = static_cast<Owner*>(lua_touserdata(state, lua_upvalueindex(1)));
        if (!retained || !retained->retained) throw std::logic_error("system services owner is unavailable");
        return **retained->retained;
    }
    static void arity(lua_State* state, int minimum, int maximum) {
        if (lua_gettop(state) < minimum || lua_gettop(state) > maximum)
            throw std::invalid_argument("unsupported argument count");
    }
    static std::string_view string(lua_State* state, int index) {
        if (lua_type(state, index) != LUA_TSTRING) throw std::invalid_argument("expected a string");
        std::size_t size = 0;
        const char* bytes = lua_tolstring(state, index, &size);
        return {bytes, size};
    }
    static std::int64_t epoch(lua_Number value) {
        if (!std::isfinite(value) || std::floor(value) != value
            || value < static_cast<lua_Number>(minimum_epoch) || value > static_cast<lua_Number>(maximum_epoch))
            throw std::invalid_argument("Unix time must be integral seconds in Gregorian years 1..9999");
        return static_cast<std::int64_t>(value);
    }
    static std::int64_t number_epoch(lua_State* state, int index) {
        if (lua_type(state, index) != LUA_TNUMBER) throw std::invalid_argument("expected Unix seconds as a number");
        return epoch(lua_tonumber(state, index));
    }
    static std::int64_t wall(Impl& impl) {
        if (!impl.options.wall_time) throw std::logic_error("wall time requires an explicit provider");
        const auto value = impl.options.wall_time();
        if (value < minimum_epoch || value > maximum_epoch)
            throw std::invalid_argument("wall time provider returned an out-of-range epoch");
        return value;
    }
    static int field(lua_State* state, const char* name, int fallback, int minimum, int maximum) {
        lua_pushstring(state, name); lua_rawget(state, 1);
        if (lua_isnil(state, -1) && fallback >= 0) { lua_pop(state, 1); return fallback; }
        if (lua_type(state, -1) != LUA_TNUMBER)
            throw std::invalid_argument("date table requires raw numeric year/month/day and optional hour/min/sec");
        const auto value = lua_tonumber(state, -1);
        lua_pop(state, 1);
        if (!std::isfinite(value) || std::floor(value) != value || value < minimum || value > maximum)
            throw std::invalid_argument("date table field is outside the bounded civil range");
        return static_cast<int>(value);
    }
    static void validate_platform(const LuaSystemPlatformInfo& value) {
        const auto valid = [](std::string_view text) {
            if (text.empty() || text.size() > 64) return false;
            for (const unsigned char c : text) if (c < 0x20 || c > 0x7e) return false;
            return true;
        };
        if (!valid(value.host_platform)) throw std::invalid_argument("platform provider requires a bounded ASCII host name");
        if (value.windows_version && (!valid(*value.windows_version) || value.host_platform != "windows"))
            throw std::invalid_argument("Windows version requires a real Windows host and bounded ASCII value");
    }
    // Intercept stock registration in a fresh private state: only date is ever
    // stored. execute/exit/getenv/etc. closures are discarded, never published.
    static int date_registration(lua_State* state) {
        if (lua_type(state, 2) == LUA_TSTRING && std::strcmp(lua_tostring(state, 2), "date") == 0) {
            lua_pushvalue(state, 2); lua_pushvalue(state, 3); lua_rawset(state, 1);
        }
        return 0;
    }
    static int open_date(lua_State* state) {
        auto* impl = static_cast<Impl*>(lua_touserdata(state, 1));
        lua_newtable(state);
        lua_newtable(state); lua_pushcfunction(state, date_registration);
        lua_setfield(state, -2, "__newindex"); lua_setmetatable(state, -2);
        lua_newtable(state); lua_pushvalue(state, -2); lua_setfield(state, -2, "os");
        lua_setfield(state, LUA_REGISTRYINDEX, "_LOADED");
        luaopen_os(state);
        lua_getfield(state, -1, "date");
        impl->stock_date = lua_tocfunction(state, -1);
        if (!impl->stock_date) return luaL_error(state, "stock Lua 5.1 date formatter is unavailable");
        lua_pushboolean(state, 0); lua_rawseti(state, LUA_REGISTRYINDEX, 1);
        return 0;
    }
    static int format_date(lua_State* state) {
        auto* impl = static_cast<Impl*>(lua_touserdata(state, 1));
        lua_settop(state, 0);
        lua_pushstring(state, impl->date_format);
        lua_pushnumber(state, static_cast<lua_Number>(impl->date_epoch));
        impl->stock_date(state);
        lua_pushvalue(state, -1); lua_rawseti(state, LUA_REGISTRYINDEX, 1);
        return 0;
    }
    static void date_input(lua_State* state, Impl& impl) {
        arity(state, 0, 2);
        const auto format = lua_isnoneornil(state, 1) ? std::string_view("%Y-%m-%d %H:%M:%S") : string(state, 1);
        if (format.size() > maximum_format || format.find('\0') != format.npos)
            throw std::invalid_argument("date format exceeds 256 bytes or contains NUL");
        const bool utc = !format.empty() && format.front() == '!';
        const auto body = utc ? format.substr(1) : format;
        if (body != "*t") for (std::size_t i = 0; i < body.size(); ++i) {
            if (body[i] != '%') continue;
            if (++i == body.size() || !std::strchr("YymdHIMSwjUW%", body[i]))
                throw std::invalid_argument("date format uses an unsupported or locale-dependent directive");
        }
        impl.date_format[0] = '!';
        std::memcpy(impl.date_format + 1, body.data(), body.size());
        impl.date_format[body.size() + 1] = 0;
        const auto value = lua_isnoneornil(state, 2) ? wall(impl) : number_epoch(state, 2);
        const auto shifted = value + (utc ? 0 : impl.options.local_utc_offset_seconds);
        impl.date_epoch = epoch(static_cast<lua_Number>(shifted));
        if (static_cast<long double>(shifted) < static_cast<long double>(std::numeric_limits<std::time_t>::lowest())
            || static_cast<long double>(shifted) > static_cast<long double>(std::numeric_limits<std::time_t>::max()))
            throw std::invalid_argument("date epoch is outside the platform time_t range");
    }
    static int perform(lua_State* state) {
        auto& impl = owner(state);
        const auto method = static_cast<Method>(lua_tointeger(state, lua_upvalueindex(2)));
        switch (method) {
        case Method::time: {
            arity(state, 0, 1);
            std::int64_t value = 0;
            if (lua_isnoneornil(state, 1)) value = wall(impl);
            else {
                if (lua_type(state, 1) != LUA_TTABLE) throw std::invalid_argument("time expects a raw civil date table");
                LuaSystemCalendarTime civil;
                civil.year = field(state, "year", -1, 1, 9999);
                civil.month = field(state, "month", -1, 1, 12);
                civil.day = field(state, "day", -1, 1, 31);
                civil.hour = field(state, "hour", 12, 0, 23);
                civil.minute = field(state, "min", 0, 0, 59);
                civil.second = field(state, "sec", 0, 0, 59);
                civil.utc_offset_seconds = impl.options.local_utc_offset_seconds;
                lua_pushliteral(state, "isdst"); lua_rawget(state, 1);
                if (!lua_isnil(state, -1) && !(lua_isboolean(state, -1) && !lua_toboolean(state, -1)))
                    throw std::invalid_argument("fixed-offset civil time supports only absent/false isdst");
                lua_pop(state, 1);
                if (!impl.options.calendar_time) throw std::logic_error("civil time conversion requires an explicit provider");
                bool represented = false;
                {
                    const auto converted = impl.options.calendar_time(civil);
                    represented = converted.has_value();
                    if (converted) value = epoch(static_cast<lua_Number>(*converted));
                }
                if (!represented) { lua_pushnil(state); return 1; }
            }
            lua_pushnumber(state, static_cast<lua_Number>(value)); return 1;
        }
        case Method::date: {
            date_input(state, impl);
            int status = 0;
            { std::lock_guard<std::mutex> lock(date_mutex);
              status = lua_cpcall(impl.date_state, format_date, &impl); }
            if (status) throw std::runtime_error(error_text(impl.date_state, "private date formatter failed"));
            // The private result remains owned until the protected target call
            // completes; cpcall otherwise discards returned values.
            lua_rawgeti(impl.date_state, LUA_REGISTRYINDEX, 1);
            if (lua_isnil(impl.date_state, -1)) { lua_pushnil(state); return 1; }
            if (lua_istable(impl.date_state, -1)) {
                lua_createtable(state, 0, 9);
                for (const char* key : {"year", "month", "day", "hour", "min", "sec", "wday", "yday"}) {
                    lua_getfield(impl.date_state, -1, key);
                    const auto value = lua_tonumber(impl.date_state, -1); lua_pop(impl.date_state, 1);
                    lua_pushnumber(state, value); lua_setfield(state, -2, key);
                }
                lua_pushboolean(state, 0); lua_setfield(state, -2, "isdst");
            } else {
                std::size_t length = 0;
                const char* text = lua_tolstring(impl.date_state, -1, &length);
                if (length > maximum_date_bytes) throw std::length_error("formatted date exceeds 8192 bytes");
                lua_pushlstring(state, text, length);
            }
            return 1;
        }
        case Method::difftime: {
            arity(state, 1, 2);
            const auto first = number_epoch(state, 1);
            const auto second = lua_isnoneornil(state, 2) ? 0 : number_epoch(state, 2);
            lua_pushnumber(state, static_cast<lua_Number>(first - second)); return 1;
        }
        case Method::monotonic: {
            arity(state, 0, 0);
            if (!impl.options.monotonic_time) throw std::logic_error("monotonic time requires an explicit provider");
            const double value = impl.options.monotonic_time();
            if (!std::isfinite(value) || value < 0 || (impl.last_monotonic && value < *impl.last_monotonic))
                throw std::invalid_argument("monotonic provider returned invalid or backwards seconds");
            impl.last_monotonic = value;
            lua_pushnumber(state, value); return 1;
        }
        case Method::platform: {
            arity(state, 0, 0);
            if (!impl.options.platform_info) throw std::logic_error("platform info requires an explicit provider");
            impl.platform_result = impl.options.platform_info(); validate_platform(impl.platform_result);
            lua_createtable(state, 0, 2);
            lua_pushlstring(state, impl.platform_result.host_platform.data(), impl.platform_result.host_platform.size());
            lua_setfield(state, -2, "host_platform");
            if (impl.platform_result.windows_version) {
                lua_pushlstring(state, impl.platform_result.windows_version->data(), impl.platform_result.windows_version->size());
                lua_setfield(state, -2, "windows_version");
            }
            return 1;
        }
        case Method::capabilities: {
            arity(state, 0, 0);
            lua_createtable(state, 0, 13);
            const auto flag = [state](const char* key, bool value) {
                lua_pushboolean(state, value); lua_setfield(state, -2, key);
            };
            flag("wall_time", bool(impl.options.wall_time)); flag("date", true); flag("difftime", true);
            flag("calendar_time", bool(impl.options.calendar_time)); flag("monotonic_time", bool(impl.options.monotonic_time));
            flag("platform_info", bool(impl.options.platform_info)); flag("isolated_remove", bool(impl.options.remove));
            flag("isolated_rename", bool(impl.options.rename)); flag("process_execution", false);
            flag("command_processor_available", false);
            flag("process_exit", false); flag("environment", false); flag("temporary_files", false); flag("cpu_clock", false);
            lua_pushinteger(state, impl.options.local_utc_offset_seconds); lua_setfield(state, -2, "local_utc_offset_seconds");
            return 1;
        }
        case Method::execute:
            arity(state, 0, 1);
            if (lua_isnoneornil(state, 1)) {
                // Lua 5.1's no-command form is an availability query. The
                // embedding exposes no command processor, independent of the
                // machine's own shell; probing libc system(NULL) is unnecessary.
                lua_pushinteger(state, 0); return 1;
            }
            if (lua_type(state, 1) != LUA_TSTRING) throw std::invalid_argument("execute expects nil or a command string");
            throw std::logic_error("command execution is unsupported: no embedding command processor provider");
        case Method::remove: case Method::rename: {
            arity(state, method == Method::remove ? 1 : 2, method == Method::remove ? 1 : 2);
            const auto from = string(state, 1);
            const auto to = method == Method::rename ? string(state, 2) : std::string_view{};
            // All owned C++ arguments/results finish before target Lua allocation.
            {
                const auto file_key = [&](std::string_view name) {
                    if (impl.options.save_data_path)
                        if (auto key = impl.options.save_data_path->map_script_file(name)) return *key;
                    return resource_key(name);
                };
                const auto from_key = file_key(from);
                if (method == Method::remove) {
                    if (!impl.options.remove) throw std::logic_error("remove requires an explicitly isolated store provider");
                    impl.file_result = impl.options.remove(from_key);
                } else {
                    const auto to_key = file_key(to);
                    if (!impl.options.rename) throw std::logic_error("rename requires an explicitly isolated store provider");
                    impl.file_result = impl.options.rename(from_key, to_key);
                }
            }
            if (impl.file_result.success) { lua_pushboolean(state, 1); return 1; }
            if (impl.file_result.message.empty() || impl.file_result.message.size() > 2048 || impl.file_result.error_code <= 0)
                throw std::invalid_argument("failed isolated operation requires a bounded message and positive error code");
            lua_pushnil(state); lua_pushlstring(state, impl.file_result.message.data(), impl.file_result.message.size());
            lua_pushinteger(state, impl.file_result.error_code); return 3;
        }
        case Method::clock: throw std::logic_error("CPU clock is unavailable; monotonic time is a separate explicit service");
        default: throw std::logic_error("process execution/exit, environment, locale and temporary files are denied");
        }
    }
    static int entry(lua_State* state) {
        auto& impl = owner(state); impl.check();
        const int count = lua_gettop(state);
        if (!lua_checkstack(state, 2)) throw std::bad_alloc();
        lua_pushvalue(state, lua_upvalueindex(2)); lua_insert(state, 1);
        impl.busy = true;
        const int status = lua_pcall(state, count, LUA_MULTRET, 0);
        impl.busy = false; impl.clear_results();
        if (status) return lua_error(state);
        return lua_gettop(state);
    }
    static int owner_gc(lua_State* state) noexcept {
        auto* retained = static_cast<Owner*>(lua_touserdata(state, 1));
        if (retained && retained->retained) {
            (**retained->retained).retire(); delete retained->retained; retained->retained = nullptr;
        }
        return 0;
    }
    static void method(lua_State* state, int table, int retained, const char* name, Method kind) {
        lua_pushvalue(state, retained); lua_pushinteger(state, static_cast<int>(kind));
        lua_pushcclosure(state, safe<perform>, 2);
        const int operation = lua_gettop(state);
        lua_pushvalue(state, retained); lua_pushvalue(state, operation);
        lua_pushcclosure(state, safe<entry>, 2); lua_setfield(state, table, name);
        lua_pop(state, 1);
    }
    static int install_entry(lua_State* state) {
        auto* service = static_cast<LuaSystemServices*>(lua_touserdata(state, 1));
        lua_pushliteral(state, "os"); lua_rawget(state, LUA_GLOBALSINDEX);
        if (!lua_isnil(state, -1)) throw std::logic_error("an os global already exists");
        lua_pop(state, 1);
        lua_pushliteral(state, "_LOADED"); lua_rawget(state, LUA_REGISTRYINDEX);
        if (lua_istable(state, -1)) {
            lua_pushliteral(state, "os"); lua_rawget(state, -2);
            if (!lua_isnil(state, -1)) throw std::logic_error("registry._LOADED.os already exists; open only safe standard libraries");
            lua_pop(state, 1);
        }
        lua_pop(state, 1);
        lua_createtable(state, 0, 2);
        lua_pushcfunction(state, owner_gc); lua_setfield(state, -2, "__gc");
        lua_pushliteral(state, "protected system services owner"); lua_setfield(state, -2, "__metatable");
        auto* retained = static_cast<Owner*>(lua_newuserdata(state, sizeof(Owner)));
        *retained = {};
        const int retained_index = lua_gettop(state);
        lua_pushvalue(state, -2); lua_setmetatable(state, retained_index);
        retained->retained = new std::shared_ptr<Impl>(service->impl_);
        lua_createtable(state, 0, 15);
        const int os = lua_gettop(state);
        method(state, os, retained_index, "time", Method::time);
        method(state, os, retained_index, "date", Method::date);
        method(state, os, retained_index, "difftime", Method::difftime);
        method(state, os, retained_index, "monotonic", Method::monotonic);
        method(state, os, retained_index, "platform", Method::platform);
        method(state, os, retained_index, "capabilities", Method::capabilities);
        method(state, os, retained_index, "remove", Method::remove);
        method(state, os, retained_index, "rename", Method::rename);
        method(state, os, retained_index, "execute", Method::execute);
        method(state, os, retained_index, "exit", Method::exit);
        method(state, os, retained_index, "getenv", Method::getenv);
        method(state, os, retained_index, "setlocale", Method::setlocale);
        method(state, os, retained_index, "tmpname", Method::tmpname);
        method(state, os, retained_index, "clock", Method::clock);
        lua_pushliteral(state, "os"); lua_pushvalue(state, os); lua_rawset(state, LUA_GLOBALSINDEX);
        service->impl_->installed = true;
        return 0;
    }
};

LuaSystemServices::LuaSystemServices(LuaSystemServicesOptions options)
    : impl_(std::make_shared<Impl>(std::move(options))) {}
LuaSystemServices::~LuaSystemServices() { impl_->retire(); }
void LuaSystemServices::install(lua_State* state) {
    impl_->check();
    if (!state || impl_->installed) throw std::logic_error("system services require one explicit installation on a live state");
    const int top = lua_gettop(state);
    const int status = lua_cpcall(state, Impl::safe<Impl::install_entry>, this);
    if (status) {
        char message[512]{};
        std::snprintf(message, sizeof(message), "%s", Impl::error_text(state, "system services installation failed"));
        lua_settop(state, top); impl_->retire();
        throw std::runtime_error(message);
    }
    lua_settop(state, top);
}
LuaSystemPlatformInfo LuaSystemServices::query_platform() const {
    impl_->check();
    if (!impl_->options.platform_info) throw std::logic_error("platform info requires an explicit provider");
    impl_->busy = true;
    try {
        auto result = impl_->options.platform_info();
        Impl::validate_platform(result); impl_->busy = false;
        return result;
    } catch (...) { impl_->busy = false; throw; }
}
}
