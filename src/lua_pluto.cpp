// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/lua_pluto.hpp"
extern "C" {
#include <lua.h>
#include <lauxlib.h>
}
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace selenis {
namespace {
static_assert(sizeof(lua_Number) == 8 && std::numeric_limits<lua_Number>::is_iec559,
              "Native Pluto requires binary64 Lua numbers");
}

struct LuaPluto::Impl {
    struct Owner { std::shared_ptr<Impl>* retained = nullptr; };
    LuaPlutoLimits limits;
    const LuaPlutoWriteFormat format;
    std::thread::id thread = std::this_thread::get_id();
    bool installed = false, retired = false, busy = false;
    std::string wire;
    std::unordered_set<std::string> permanent_keys;
    std::unordered_set<std::uint32_t> native_ids;
    std::unordered_map<std::string, std::uint32_t> native_values;
    std::string_view input;
    std::size_t position = 0, entries = 0, table_count = 0;
    std::uint32_t native_high_water = 0;

    explicit Impl(LuaPlutoLimits value, LuaPlutoWriteFormat output) : limits(value), format(output) {
        if (!limits.max_blob_bytes || limits.max_blob_bytes > 8 * 1024 * 1024
            || !limits.max_string_bytes || limits.max_string_bytes > limits.max_blob_bytes
            || !limits.max_tables || limits.max_tables > LuaPlutoLimits::maximum_tables
            || !limits.max_entries || limits.max_entries > 65536
            || !limits.max_permanents || limits.max_permanents > 4096
            || !limits.max_depth || limits.max_depth > 128)
            throw std::invalid_argument("Pluto limits exceed the bounded graph profile");
        switch (format) {
        case LuaPlutoWriteFormat::native_data_le32:
        case LuaPlutoWriteFormat::native_data_le64: break;
        default: throw std::invalid_argument("unsupported Pluto write format");
        }
    }
    void check() const {
        if (thread != std::this_thread::get_id())
            throw std::logic_error("Pluto service belongs to its construction thread");
        if (retired) throw std::logic_error("Pluto service owner is retired");
        if (busy) throw std::logic_error("Pluto service callback reentry is unsupported");
    }
    void clear_work() noexcept {
        std::string().swap(wire);
        decltype(permanent_keys)().swap(permanent_keys);
        decltype(native_ids)().swap(native_ids);
        decltype(native_values)().swap(native_values);
        input = {};
        position = entries = table_count = 0;
        native_high_water = 0;
    }
    void retire() noexcept { retired = true; clear_work(); }
    template<int (*Function)(lua_State*)>
    static int safe(lua_State* state) noexcept {
        char message[512]{};
        try { return Function(state); }
        catch (const std::exception& error) {
            std::snprintf(message, sizeof(message), "Selenis Pluto: %s", error.what());
        }
        catch (...) {
            std::snprintf(message, sizeof(message), "Selenis Pluto: callback failed");
        }
        return luaL_error(state, "%s", message);
    }
    static const char* error_text(lua_State* state) noexcept {
        return lua_type(state, -1) == LUA_TSTRING ? lua_tostring(state, -1) : "Pluto installation failed";
    }
    static Impl& owner(lua_State* state) {
        auto* retained = static_cast<Owner*>(lua_touserdata(state, lua_upvalueindex(1)));
        if (!retained || !retained->retained) throw std::logic_error("Pluto service owner is unavailable");
        return **retained->retained;
    }
    static std::string_view string(lua_State* state, int index) {
        if (lua_type(state, index) != LUA_TSTRING) throw std::invalid_argument("expected a byte string");
        std::size_t size = 0;
        const char* data = lua_tolstring(state, index, &size);
        return {data, size};
    }
    static bool scalar(lua_State* state, int index) {
        const int type = lua_type(state, index);
        return type == LUA_TBOOLEAN || type == LUA_TNUMBER || type == LUA_TSTRING;
    }
    static lua_Number number(lua_State* state, int index) {
        const auto value = lua_tonumber(state, index);
        if (!std::isfinite(value)) throw std::invalid_argument("non-finite graph numbers are unsupported");
        return value;
    }
    void append(const char* bytes, std::size_t count) {
        if (count > limits.max_blob_bytes - wire.size()) throw std::length_error("graph byte budget exceeded");
        wire.append(bytes, count);
    }
    void u32(std::uint32_t value) {
        char bytes[4];
        for (unsigned i = 0; i < 4; ++i) bytes[i] = static_cast<char>((value >> (8 * i)) & 255);
        append(bytes, sizeof(bytes));
    }
    void write_number(lua_Number value) {
        std::uint64_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        char bytes[8];
        for (unsigned i = 0; i < 8; ++i) bytes[i] = static_cast<char>((bits >> (8 * i)) & 255);
        append(bytes, sizeof(bytes));
    }
    void validate_permanents(lua_State* state, int table, bool persisting) {
        std::size_t count = 0, bytes = 0;
        lua_pushnil(state);
        while (lua_next(state, table)) {
            if (++count > limits.max_permanents) throw std::length_error("permanent object count budget exceeded");
            const int index = persisting ? lua_gettop(state) : lua_gettop(state) - 1;
            if (!scalar(state, index))
                throw std::invalid_argument("permanent identifiers must be booleans, finite numbers or byte strings");
            // Canonicalize Lua key equality, including numeric +/-zero. Owned
            // strings never cross an allocating Lua call or longjmp.
            {
                const int object = persisting ? lua_gettop(state) - 1 : lua_gettop(state);
                if (lua_type(state, object) == LUA_TNUMBER) (void)number(state, object);
                std::string token;
                const int type = lua_type(state, index);
                token.push_back(static_cast<char>(type));
                if (type == LUA_TSTRING) {
                    const auto text = string(state, index);
                    if (text.size() > limits.max_string_bytes) throw std::length_error("permanent string byte budget exceeded");
                    token.append(text.data(), text.size());
                } else if (type == LUA_TBOOLEAN) token.push_back(static_cast<char>(lua_toboolean(state, index)));
                else {
                    auto value = number(state, index);
                    if (value == 0) value = 0;
                    token.append(reinterpret_cast<const char*>(&value), sizeof(value));
                }
                if (token.size() > limits.max_blob_bytes - bytes)
                    throw std::length_error("permanent identifier byte budget exceeded");
                bytes += token.size();
                if (persisting && !permanent_keys.insert(std::move(token)).second)
                    throw std::invalid_argument("permanent identifiers must be unique when persisting");
            }
            lua_pop(state, 1);
        }
    }
    std::string native_key(lua_State* state, int index) {
        const int type = lua_type(state, index);
        std::string key(1, static_cast<char>(type));
        if (type == LUA_TBOOLEAN) key.push_back(static_cast<char>(lua_toboolean(state, index)));
        else if (type == LUA_TNUMBER) {
            auto value = number(state, index);
            // The native reference table uses Lua key equality: both signed
            // zeros reuse the first value's identity and serialized payload.
            if (value == 0) value = 0;
            key.append(reinterpret_cast<const char*>(&value), sizeof(value));
        } else {
            // Lua 5.1 strings are interned. Pointer tokens are private, bounded
            // work keys, never emitted to wire; traversal allocates no Lua data.
            const void* value = type == LUA_TSTRING ? string(state, index).data() : lua_topointer(state, index);
            key.append(reinterpret_cast<const char*>(&value), sizeof(value));
        }
        return key;
    }
    std::uint32_t next_native_id() {
        const auto maximum = limits.max_entries * 2 + limits.max_tables + limits.max_permanents + 1;
        if (native_high_water >= maximum) throw std::length_error("native Pluto object count budget exceeded");
        return ++native_high_water;
    }
    void native_reference(std::uint32_t id = 0) { u32(0); u32(id); }
    void native_header(std::uint32_t id, unsigned type) { u32(1); u32(id); u32(type); }
    void encode_native_scalar(lua_State* state, int index, unsigned width, std::uint32_t id) {
        switch (lua_type(state, index)) {
        case LUA_TBOOLEAN:
            native_header(id, 1); u32(lua_toboolean(state, index) ? 1 : 0); return;
        case LUA_TNUMBER:
            native_header(id, 3); write_number(number(state, index)); return;
        case LUA_TSTRING: {
            const auto value = string(state, index);
            if (value.size() > limits.max_string_bytes) throw std::length_error("graph string byte budget exceeded");
            native_header(id, 4); u32(static_cast<std::uint32_t>(value.size()));
            if (width == 8) u32(0);
            append(value.data(), value.size()); return;
        }
        default: throw std::invalid_argument("native Pluto permanent identifier must be scalar");
        }
    }
    void encode_native(lua_State* state, int index, std::size_t depth, unsigned width) {
        if (lua_isnil(state, index)) { native_reference(); return; }
        std::uint32_t id = 0;
        {
            auto key = native_key(state, index);
            const auto existing = native_values.find(key);
            if (existing != native_values.end()) { native_reference(existing->second); return; }
            id = next_native_id();
            native_values.emplace(std::move(key), id);
        }
        lua_pushvalue(state, index); lua_rawget(state, 1);
        if (!lua_isnil(state, -1)) {
            native_header(id, 101);
            // Identifiers bypass substitution/reference lookup. Even [x]=x
            // must write a complete scalar, not refer to its unfinished owner.
            encode_native_scalar(state, lua_gettop(state), width, next_native_id());
            lua_pop(state, 1); return;
        }
        lua_pop(state, 1);
        if (scalar(state, index)) { encode_native_scalar(state, index, width, id); return; }
        if (lua_type(state, index) != LUA_TTABLE)
            throw std::invalid_argument("unregistered function, userdata, thread or nil is outside the pure-data graph profile");
        if (depth > limits.max_depth) throw std::length_error("graph depth budget exceeded");
        if (lua_getmetatable(state, index)) {
            lua_pop(state, 1);
            throw std::invalid_argument("unregistered metatables and special persistence are unsupported");
        }
        if (table_count == limits.max_tables) throw std::length_error("graph table count budget exceeded");
        ++table_count;
        native_header(id, 5); u32(0); native_reference();
        lua_pushnil(state);
        while (lua_next(state, index)) {
            if (entries == limits.max_entries) throw std::length_error("graph entry count budget exceeded");
            ++entries;
            encode_native(state, lua_gettop(state) - 1, depth + 1, width);
            encode_native(state, lua_gettop(state), depth + 1, width);
            lua_pop(state, 1);
        }
        native_reference();
    }
    std::string_view take(std::size_t count) {
        if (count > input.size() - position) throw std::invalid_argument("truncated Pluto data wire");
        const auto value = input.substr(position, count);
        position += count;
        return value;
    }
    std::uint32_t read_u32() {
        const auto bytes = take(4);
        std::uint32_t value = 0;
        for (unsigned i = 0; i < 4; ++i) value |= std::uint32_t(static_cast<unsigned char>(bytes[i])) << (8 * i);
        return value;
    }
    void decode_number(lua_State* state) {
        const auto bytes = take(8);
        std::uint64_t bits = 0;
        for (unsigned i = 0; i < 8; ++i) bits |= std::uint64_t(static_cast<unsigned char>(bytes[i])) << (8 * i);
        lua_Number value = 0;
        std::memcpy(&value, &bits, sizeof(value));
        if (!std::isfinite(value)) throw std::invalid_argument("non-finite graph numbers are unsupported");
        lua_pushnumber(state, value);
    }
    // Bounded data-only reader for the public Pluto 5.1 little-endian layout.
    // This uses the public Lua API; it does not restore VM internals, closures,
    // metatables or special persistence. All work survives Lua OOM in Impl.
    void decode_native(lua_State* state, std::size_t depth, unsigned size_bytes, bool identifier = false) {
        const auto first = read_u32(), id = read_u32();
        if (first > 1 || id > static_cast<std::uint32_t>(std::numeric_limits<int>::max()))
            throw std::invalid_argument("invalid native Pluto object header");
        if (!first) {
            if (!id) lua_pushnil(state);
            else {
                if (!native_ids.count(id)) throw std::invalid_argument("invalid or forward native Pluto reference");
                lua_rawgeti(state, 4, static_cast<int>(id));
                if (lua_isnil(state, -1)) throw std::invalid_argument("unfinished native Pluto reference");
            }
            if (identifier && !scalar(state, -1)) throw std::invalid_argument("native Pluto permanent identifier must be scalar");
            return;
        }
        if (!id || !native_ids.insert(id).second) throw std::invalid_argument("duplicate or zero native Pluto identity");
        if (native_ids.size() > limits.max_entries * 2 + limits.max_tables + limits.max_permanents + 1)
            throw std::length_error("native Pluto object count budget exceeded");
        const auto type = read_u32();
        if (identifier && type != 1 && type != 3 && type != 4)
            throw std::invalid_argument("native Pluto permanent identifier must be scalar");
        switch (type) {
        case 1: {
            const auto value = read_u32();
            if (value > 1) throw std::invalid_argument("invalid native Pluto boolean");
            lua_pushboolean(state, static_cast<int>(value)); break;
        }
        case 3: decode_number(state); break;
        case 4: {
            const auto length = read_u32();
            if (size_bytes == 8 && read_u32() != 0) throw std::length_error("native Pluto string length exceeds profile");
            if (length > limits.max_string_bytes) throw std::length_error("graph string byte budget exceeded");
            const auto value = take(length);
            lua_pushlstring(state, value.data(), value.size()); break;
        }
        case 5: {
            if (depth > limits.max_depth) throw std::length_error("graph depth budget exceeded");
            if (++table_count > limits.max_tables) throw std::length_error("graph table count budget exceeded");
            if (read_u32() != 0) throw std::invalid_argument("native Pluto special persistence is unsupported");
            lua_newtable(state);
            const int table = lua_gettop(state);
            // Publish before descending so self/cyclic table keys preserve identity.
            lua_pushvalue(state, table); lua_rawseti(state, 4, static_cast<int>(id));
            decode_native(state, depth + 1, size_bytes);
            if (!lua_isnil(state, -1)) throw std::invalid_argument("native Pluto metatables are unsupported");
            lua_pop(state, 1);
            for (;;) {
                decode_native(state, depth + 1, size_bytes);
                if (lua_isnil(state, -1)) { lua_pop(state, 1); return; }
                if (++entries > limits.max_entries) throw std::length_error("graph entry count budget exceeded");
                lua_pushvalue(state, -1); lua_rawget(state, table);
                const bool duplicate = !lua_isnil(state, -1); lua_pop(state, 1);
                if (duplicate) throw std::invalid_argument("duplicate native Pluto table key");
                decode_native(state, depth + 1, size_bytes);
                if (lua_isnil(state, -1)) throw std::invalid_argument("native Pluto table value is nil");
                lua_rawset(state, table);
            }
        }
        case 101:
            decode_native(state, depth + 1, size_bytes, true); lua_rawget(state, 3);
            if (lua_isnil(state, -1)) throw std::invalid_argument("permanent identifier is missing from the inverse table");
            if (lua_type(state, -1) == LUA_TNUMBER) (void)number(state, -1);
            break;
        default: throw std::invalid_argument("unsupported native Pluto type: only data graphs and scalar permanents are accepted");
        }
        lua_pushvalue(state, -1); lua_rawseti(state, 4, static_cast<int>(id));
    }
    void import_native(lua_State* state) {
        // Native files have no architecture header. Require a complete parse
        // under one of the two bounded size_t profiles; never accept a prefix.
        char diagnostic[384]{};
        for (unsigned width : {8u, 4u}) {
            position = entries = table_count = 0;
            native_ids.clear();
            lua_settop(state, 3); lua_newtable(state);
            try {
                decode_native(state, 1, width);
                if (position != input.size()) throw std::invalid_argument("trailing bytes after native Pluto root");
                return;
            } catch (const std::invalid_argument& error) {
                std::snprintf(diagnostic, sizeof(diagnostic), "%s", error.what());
            } catch (const std::length_error& error) {
                std::snprintf(diagnostic, sizeof(diagnostic), "%s", error.what());
            }
        }
        throw std::invalid_argument(std::string("unsupported native Pluto data wire: ") + diagnostic);
    }
    static int perform(lua_State* state) {
        auto& impl = owner(state);
        const bool persisting = lua_toboolean(state, lua_upvalueindex(2)) != 0;
        // Rev3294 normalizes the Lua argument stack before checking values.
        // Numeric byte input follows Lua's own string conversion inside this
        // protected operation, so allocation errors retain the owner cleanup.
        lua_settop(state, 2);
        if (!persisting) (void)luaL_checklstring(state, 2, nullptr);
        if (lua_type(state, 1) != LUA_TTABLE) throw std::invalid_argument("permstable must be a table");
        // Reserve all recursive stack slots before traversal. Encoding then
        // performs no allocating Lua operations until publication of the blob.
        if (!lua_checkstack(state, static_cast<int>(impl.limits.max_depth * 4 + 32))) throw std::bad_alloc();
        if (persisting) {
            impl.validate_permanents(state, 1, true);
            impl.encode_native(state, 2, 1,
                impl.format == LuaPlutoWriteFormat::native_data_le32 ? 4u : 8u);
            lua_pushlstring(state, impl.wire.data(), impl.wire.size()); return 1;
        }
        impl.input = string(state, 2);
        if (impl.input.size() > impl.limits.max_blob_bytes) throw std::length_error("graph byte budget exceeded");
        // Snapshot inverse permanents before constructing objects. Later GC
        // finalizers cannot replace the caller's mapping during restoration.
        lua_newtable(state);
        std::size_t count = 0;
        lua_pushnil(state);
        while (lua_next(state, 1)) {
            if (++count > impl.limits.max_permanents) throw std::length_error("permanent object count budget exceeded");
            lua_pushvalue(state, -2); lua_pushvalue(state, -2); lua_rawset(state, 3);
            lua_pop(state, 1);
        }
        // Creation of the snapshot can run a finalizer. Validate the actual
        // captured mapping, including any changes made before it was frozen.
        impl.validate_permanents(state, 3, false);
        impl.import_native(state);
        return 1;
    }
    static int entry(lua_State* state) {
        auto& impl = owner(state); impl.check();
        const int count = lua_gettop(state);
        if (!lua_checkstack(state, 2)) throw std::bad_alloc();
        lua_pushvalue(state, lua_upvalueindex(2)); lua_insert(state, 1);
        impl.busy = true;
        const int status = lua_pcall(state, count, LUA_MULTRET, 0);
        // All allocating work belongs to Impl; Lua longjmp lands here before
        // cleanup, with no C++ RAII objects skipped inside the protected call.
        impl.clear_work(); impl.busy = false;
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
    static void method(lua_State* state, int table, int retained, const char* name, bool persisting) {
        lua_pushvalue(state, retained); lua_pushboolean(state, persisting);
        lua_pushcclosure(state, safe<perform>, 2);
        const int operation = lua_gettop(state);
        lua_pushvalue(state, retained); lua_pushvalue(state, operation);
        lua_pushcclosure(state, safe<entry>, 2); lua_setfield(state, table, name);
        lua_pop(state, 1);
    }
    static int install_entry(lua_State* state) {
        auto* service = static_cast<LuaPluto*>(lua_touserdata(state, 1));
        lua_pushliteral(state, "pluto"); lua_rawget(state, LUA_GLOBALSINDEX);
        if (!lua_isnil(state, -1)) throw std::logic_error("a pluto global already exists");
        lua_pop(state, 1);
        lua_pushliteral(state, "_LOADED"); lua_rawget(state, LUA_REGISTRYINDEX);
        if (lua_istable(state, -1)) {
            lua_pushliteral(state, "pluto"); lua_rawget(state, -2);
            if (!lua_isnil(state, -1)) throw std::logic_error("registry._LOADED.pluto already exists");
            lua_pop(state, 1);
        }
        lua_pop(state, 1);
        lua_createtable(state, 0, 2);
        lua_pushcfunction(state, owner_gc); lua_setfield(state, -2, "__gc");
        lua_pushliteral(state, "protected Pluto service owner"); lua_setfield(state, -2, "__metatable");
        auto* retained = static_cast<Owner*>(lua_newuserdata(state, sizeof(Owner)));
        *retained = {};
        const int retained_index = lua_gettop(state);
        lua_pushvalue(state, -2); lua_setmetatable(state, retained_index);
        retained->retained = new std::shared_ptr<Impl>(service->impl_);
        lua_createtable(state, 0, 5);
        const int table = lua_gettop(state);
        method(state, table, retained_index, "persist", true);
        method(state, table, retained_index, "unpersist", false);
        const char* format = service->impl_->format == LuaPlutoWriteFormat::native_data_le32
            ? "native-pluto51-data-le32" : "native-pluto51-data-le64";
        lua_pushstring(state, format); lua_setfield(state, table, "_FORMAT");
        lua_pushboolean(state, 1); lua_setfield(state, table, "_NATIVE_DATA_IMPORT");
        lua_pushboolean(state, 1);
        lua_setfield(state, table, "_NATIVE_DATA_EXPORT");
        lua_pushliteral(state, "pluto"); lua_pushvalue(state, table); lua_rawset(state, LUA_GLOBALSINDEX);
        service->impl_->installed = true;
        return 0;
    }
};

LuaPluto::LuaPluto(LuaPlutoLimits limits, LuaPlutoWriteFormat format)
    : impl_(std::make_shared<Impl>(limits, format)) {}
LuaPluto::~LuaPluto() { impl_->retire(); }
void LuaPluto::install(lua_State* state) {
    impl_->check();
    if (!state || impl_->installed) throw std::logic_error("Pluto requires one explicit installation on a live state");
    const int top = lua_gettop(state);
    const int status = lua_cpcall(state, Impl::safe<Impl::install_entry>, this);
    if (status) {
        char message[512]{};
        std::snprintf(message, sizeof(message), "%s", Impl::error_text(state));
        lua_settop(state, top); impl_->retire();
        throw std::runtime_error(message);
    }
    lua_settop(state, top);
}
bool LuaPluto::is_native_saved_table(std::string_view bytes) {
    // The root is a newly defined ordinary table. Its reference ID can be sparse.
    constexpr std::string_view first("\x01\0\0\0", 4);
    constexpr std::string_view table("\x05\0\0\0\0\0\0\0", 8);
    const LuaPlutoLimits limits;
    if (bytes.size() < 32 || bytes.size() > limits.max_blob_bytes ||
        bytes.substr(0, 4) != first || bytes.substr(8, 8) != table)
        return false;

    Impl decoder(limits, LuaPlutoWriteFormat::native_data_le64);
    decoder.input = bytes;
    std::unique_ptr<lua_State, decltype(&lua_close)> state(luaL_newstate(), lua_close);
    if (!state) throw std::bad_alloc();
    struct Probe { Impl& decoder; bool table; std::exception_ptr error; } probe{decoder, false, {}};
    const auto validate = [](lua_State* s) -> int {
        auto& work = *static_cast<Probe*>(lua_touserdata(s, 1));
        try {
            if (!lua_checkstack(s, static_cast<int>(work.decoder.limits.max_depth * 4 + 32)))
                throw std::bad_alloc();
            lua_settop(s, 2);
            lua_newtable(s); // Empty inverse permanents at index 3.
            work.decoder.import_native(s);
            work.table = lua_istable(s, -1);
        } catch (const std::invalid_argument&) {
            // Both word sizes rejected this file; leave it outside the writable namespace.
        } catch (...) {
            work.error = std::current_exception();
        }
        return 0;
    };
    const int status = lua_cpcall(state.get(), validate, &probe);
    if (status == LUA_ERRMEM) throw std::bad_alloc();
    if (status != 0) throw std::runtime_error("could not inspect a native Lua save table");
    if (probe.error) std::rethrow_exception(probe.error);
    return probe.table;
}
std::size_t LuaPluto::owned_work_bytes() const {
    if (impl_->thread != std::this_thread::get_id()) throw std::logic_error("Pluto service belongs to its construction thread");
    std::size_t result = impl_->wire.capacity() > std::string().capacity() ? impl_->wire.capacity() : 0;
    result += impl_->native_ids.size() * sizeof(decltype(impl_->native_ids)::value_type);
    result += impl_->native_values.size() * sizeof(decltype(impl_->native_values)::value_type);
    for (const auto& item : impl_->native_values) result += item.first.size();
    for (const auto& key : impl_->permanent_keys) result += key.size();
    return result;
}
}
