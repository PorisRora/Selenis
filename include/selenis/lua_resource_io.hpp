// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/resources.hpp"
#include "selenis/isolated_file_store.hpp"
#include "selenis/save_data_path.hpp"
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

struct lua_State;

namespace selenis {
// Explicit project resource IO, not the ordinary Lua IO library or native save IO.
class LuaResourceIo {
public:
    using ReadCallback = std::function<std::optional<std::string>(std::string_view)>;
    explicit LuaResourceIo(ReadCallback read, ResourceLimits limits = {},
                           std::shared_ptr<IsolatedFileStore> writable = {},
                           std::optional<SaveDataPath> save_data_path = {});
    ~LuaResourceIo();
    LuaResourceIo(const LuaResourceIo&) = delete;
    LuaResourceIo& operator=(const LuaResourceIo&) = delete;
    LuaResourceIo(LuaResourceIo&&) = delete;
    LuaResourceIo& operator=(LuaResourceIo&&) = delete;

    // Installs only on explicit request; rejects an existing io global.
    // The callback must be synchronous and must not enter Lua or reenter this object.
    void install(lua_State* state);
    std::size_t open_file_count() const;
    std::size_t owned_bytes() const;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};
}
