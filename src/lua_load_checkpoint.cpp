// SPDX-License-Identifier: GPL-3.0-or-later
#include "lua_load_checkpoint.hpp"
#include <stdexcept>

extern "C" {
#include <lua.h>
#include <lauxlib.h>
void selenis_restore_lua_table(lua_State*, int original, int saved);
}

namespace selenis {
namespace {
constexpr int seen = 2;
constexpr int tables = 3;
constexpr int functions = 4;

struct Capture {
    std::size_t limit, charged = 0;
    int filter_refs[3];
    int reference = LUA_NOREF;
    int table_count = 0, function_count = 0;

    void charge(lua_State* state, std::size_t bytes) {
        if (bytes > limit - charged) luaL_error(state, "BOWS Lua recovery snapshot exceeds preparation budget");
        charged += bytes;
    }
    bool remember(lua_State* state, int object) {
        lua_pushvalue(state, object);
        lua_rawget(state, seen);
        const bool found = !lua_isnil(state, -1);
        lua_pop(state, 1);
        if (found) return false;
        charge(state, 256);
        lua_pushvalue(state, object);
        lua_pushboolean(state, 1);
        lua_rawset(state, seen);
        return true;
    }
    void visit(lua_State* state, int object, unsigned depth) {
        const auto type = lua_type(state, object);
        if (type != LUA_TTABLE && (type != LUA_TFUNCTION || lua_iscfunction(state, object))) return;
        if (!remember(state, object)) return;
        if (depth > 256 || !lua_checkstack(state, 16)) luaL_error(state, "BOWS Lua recovery graph is too deep");

        lua_newtable(state);
        const int record = lua_gettop(state);
        lua_pushvalue(state, object);
        lua_rawseti(state, record, 1);
        if (type == LUA_TTABLE) {
            lua_newtable(state);
            const int copy = lua_gettop(state);
            lua_pushnil(state);
            while (lua_next(state, object)) {
                charge(state, 128);
                lua_pushvalue(state, -2);
                lua_pushvalue(state, -2);
                lua_rawset(state, copy);
                const int top = lua_gettop(state);
                visit(state, top - 1, depth + 1);
                visit(state, top, depth + 1);
                lua_pop(state, 1);
            }
            // The copy is only given its metatable at rollback, so weak
            // entries and objects with finalizers stay pinned by the snapshot.
            if (lua_getmetatable(state, object)) {
                visit(state, lua_gettop(state), depth + 1);
                lua_rawseti(state, record, 3);
            }
            lua_rawseti(state, record, 2);
            lua_rawseti(state, tables, ++table_count);
        } else {
            lua_getfenv(state, object);
            visit(state, lua_gettop(state), depth + 1);
            lua_rawseti(state, record, 2);
            int upvalue = 1;
            for (; lua_getupvalue(state, object, upvalue); ++upvalue) {
                charge(state, 32);
                visit(state, lua_gettop(state), depth + 1);
                lua_rawseti(state, record, upvalue + 3);
            }
            lua_pushinteger(state, upvalue - 1);
            lua_rawseti(state, record, 3);
            lua_rawseti(state, functions, ++function_count);
        }
    }

    static int prepare(lua_State* state) {
        auto* self = static_cast<Capture*>(lua_touserdata(state, 1));
        lua_newtable(state);
        lua_newtable(state);
        lua_newtable(state);
        lua_createtable(state, 3, 0);
        const int snapshot = lua_gettop(state);
        lua_pushvalue(state, LUA_GLOBALSINDEX);
        self->visit(state, lua_gettop(state), 0);
        lua_rawseti(state, snapshot, 1);
        for (int reference : self->filter_refs) {
            if (reference < 0) continue;
            lua_rawgeti(state, LUA_REGISTRYINDEX, reference);
            self->visit(state, lua_gettop(state), 0);
            lua_pop(state, 1);
        }
        lua_pushvalue(state, tables);
        lua_rawseti(state, snapshot, 2);
        lua_pushvalue(state, functions);
        lua_rawseti(state, snapshot, 3);
        self->reference = luaL_ref(state, LUA_REGISTRYINDEX);
        return 0;
    }
};
}

LuaLoadCheckpoint::~LuaLoadCheckpoint() { release(); }

std::size_t LuaLoadCheckpoint::capture(lua_State* state, std::size_t byte_limit,
    int tag_filter, int event_filter, int log_filter) {
    Capture work{byte_limit, 0, {tag_filter, event_filter, log_filter}};
    const int status = lua_cpcall(state, Capture::prepare, &work);
    if (status) {
        try {
            throw std::runtime_error(lua_type(state, -1) == LUA_TSTRING
                ? lua_tostring(state, -1) : "BOWS Lua recovery snapshot failed");
        } catch (...) { lua_pop(state, 1); throw; }
    }
    state_ = state;
    reference_ = work.reference;
    tables_ = work.table_count;
    functions_ = work.function_count;
    return work.charged;
}

void LuaLoadCheckpoint::rollback() noexcept {
    auto* state = state_;
    if (!state) return;
    const int base = lua_gettop(state);
    // All calls below only consume slots in the current Lua frame. Lua 5.1
    // supplies at least LUA_MINSTACK to its C callbacks and to the host.
    lua_rawgeti(state, LUA_REGISTRYINDEX, reference_);
    const int snapshot = base + 1;
    lua_rawgeti(state, snapshot, 2);
    for (int index = 1; index <= tables_; ++index) {
        lua_rawgeti(state, snapshot + 1, index);
        const int record = snapshot + 2;
        lua_rawgeti(state, record, 1);
        lua_rawgeti(state, record, 2);
        lua_rawgeti(state, record, 3);
        lua_setmetatable(state, record + 2);
        selenis_restore_lua_table(state, record + 1, record + 2);
        lua_settop(state, snapshot + 1);
    }
    lua_pop(state, 1);
    lua_rawgeti(state, snapshot, 1);
    lua_replace(state, LUA_GLOBALSINDEX);
    lua_rawgeti(state, snapshot, 3);
    for (int index = 1; index <= functions_; ++index) {
        lua_rawgeti(state, snapshot + 1, index);
        const int record = snapshot + 2;
        lua_rawgeti(state, record, 1);
        lua_rawgeti(state, record, 2);
        lua_setfenv(state, record + 1);
        lua_rawgeti(state, record, 3);
        const int count = static_cast<int>(lua_tointeger(state, -1));
        lua_pop(state, 1);
        for (int item = 1; item <= count; ++item) {
            lua_rawgeti(state, record, item + 3);
            lua_setupvalue(state, record + 1, item);
        }
        lua_settop(state, snapshot + 1);
    }
    lua_settop(state, base);
}

void LuaLoadCheckpoint::release() noexcept {
    if (!state_) return;
    luaL_unref(state_, LUA_REGISTRYINDEX, reference_);
    state_ = nullptr;
}
}
