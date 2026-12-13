// SPDX-License-Identifier: GPL-3.0-or-later
#include "lua_emote_player.hpp"
extern "C" {
#include <lua.h>
#include <lauxlib.h>
#include <lualib.h>
}
#include <cstdio>
#include <memory>
#include <string>

namespace {
class Player final : public serica::EmotePlayer {
public:
    bool supports(serica::EmoteMethod method) const noexcept override {
        using M = serica::EmoteMethod;
        return method == M::setVariable || method == M::getVariable ||
               method == M::isAnimating || method == M::skip || method == M::getCoord;
    }
    float getVariable(const char* key) const override { return key && name == key ? value : -1; }
    void setVariable(const char* key, float target, float duration, float easing) override {
        ++writes;
        name = key ? key : "";
        value = target;
        x = duration;
        y = easing;
    }
    void getCoord(float& a, float& b) const override { a = x; b = y; }
    bool isAnimating() const override { return !skips; }
    void skip() override { ++skips; }

    std::string name;
    float value = 0, x = 0, y = 0;
    int writes = 0, skips = 0;
};

bool execute(lua_State* state, const char* code) {
    if (luaL_dostring(state, code) == 0) return lua_gettop(state) == 0;
    const char* error = lua_tostring(state, -1);
    std::fprintf(stderr, "%s\n", error ? error : "Lua call failed");
    return false;
}
} // namespace

int main() {
    Player player;
    selenis::LuaEmotePlayer bridge;
    auto x = std::make_shared<float>(0), y = std::make_shared<float>(0);
    std::unique_ptr<lua_State, decltype(&lua_close)> vm(luaL_newstate(), &lua_close);
    auto* state = vm.get();
    if (!state) return 1;
    luaL_openlibs(state);
    bridge.install(state);
    bridge.push_proxy(state, player.borrowed_handle());
    lua_setglobal(state, "p");
    bridge.push_proxy(state, player.borrowed_handle(), true);
    lua_setglobal(state, "view");
    bridge.push_float_reference(state, x);
    lua_setglobal(state, "x");
    bridge.push_float_reference(state, y);
    lua_setglobal(state, "y");
    if (!execute(state, R"(
        assert(view:isAnimating())
        p:setVariable("mouth", 0.25, 3.5, -2)
        assert(not pcall(function() p:setVariable("mouth", 1, 2, "invalid") end))
        assert(not pcall(function() view:skip() end))
        assert(not pcall(function() view:getCoord(x, 1) end))
        assert(view:getVariable("mouth") == 0.25)
        view:getCoord(x, y)
        p:skip()
        assert(not view:isAnimating())
    )")) return 2;
    if (player.writes != 1 || player.skips != 1 || *x != 3.5f || *y != -2.0f) return 3;
    player.invalidate_handles();
    return execute(state, "assert(not pcall(function() p:skip() end))") && player.skips == 1 ? 0 : 4;
}
