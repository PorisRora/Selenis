// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "serica/emote_player.hpp"
#include <memory>
struct lua_State;
namespace selenis {
// Internal embedding adapter; installing it creates no Lua global or constructor.
// It does not advertise Runtime capability or implement any Player domain.
class LuaEmotePlayer {
public:
    LuaEmotePlayer();
    ~LuaEmotePlayer();
    LuaEmotePlayer(const LuaEmotePlayer&) = delete;
    LuaEmotePlayer& operator=(const LuaEmotePlayer&) = delete;
    // One VM on the construction thread. Host calls use protected Lua operations.
    void install(lua_State*, bool bridge_extensions = false);
    // Repeated pushes deliberately produce distinct userdata identities.
    void push_proxy(lua_State*, const serica::EmotePlayerHandle&, bool constant = false);
    // Explicit Bridge embedding class-map policy, not native global registration.
    // Clone returns nil for empty; nonempty needs this class and is never Proxy.
    void register_interface_results(lua_State*);
    void push_interface(lua_State*, const serica::EmotePlayerHandle&, bool constant = false);
    // Reference userdata has no Lua constructor/getter. The embedding retains
    // its float; Lua only borrows it. Used for the evidenced float& arguments.
    void push_float_reference(lua_State*, const std::shared_ptr<float>&);
private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};
} // namespace selenis
