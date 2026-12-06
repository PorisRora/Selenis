// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>

struct lua_State;

namespace selenis {
// Keeps the existing objects alive while a load can still fail. Opaque C
// userdata and coroutine stacks remain owned by their respective consumers.
class LuaLoadCheckpoint {
public:
    LuaLoadCheckpoint() = default;
    ~LuaLoadCheckpoint();
    LuaLoadCheckpoint(const LuaLoadCheckpoint&) = delete;
    LuaLoadCheckpoint& operator=(const LuaLoadCheckpoint&) = delete;

    std::size_t capture(lua_State* state, std::size_t byte_limit, int tag_filter, int event_filter, int log_filter);
    void rollback() noexcept;
    void release() noexcept;

private:
    lua_State* state_ = nullptr;
    int reference_ = -2;
    int tables_ = 0;
    int functions_ = 0;
};
}
