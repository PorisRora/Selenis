// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <memory>
#include <string_view>

struct lua_State;

namespace selenis {
struct LuaPlutoLimits {
    static constexpr std::size_t maximum_tables = 16384;

    std::size_t max_blob_bytes = 8 * 1024 * 1024;
    std::size_t max_string_bytes = 1024 * 1024;
    std::size_t max_tables = maximum_tables;
    std::size_t max_entries = 65536;
    std::size_t max_permanents = 4096;
    std::size_t max_depth = 64;
};

enum class LuaPlutoWriteFormat {
    native_data_le32,
    native_data_le64,
};

// Bounded Pluto 5.1 data graphs with LE32 or LE64 string lengths.
class LuaPluto {
public:
    explicit LuaPluto(LuaPlutoLimits limits = {},
                      LuaPlutoWriteFormat format = LuaPlutoWriteFormat::native_data_le64);
    ~LuaPluto();
    LuaPluto(const LuaPluto&) = delete;
    LuaPluto& operator=(const LuaPluto&) = delete;
    LuaPluto(LuaPluto&&) = delete;
    LuaPluto& operator=(LuaPluto&&) = delete;

    // One explicit installation on the construction thread. Rejects an
    // existing pluto global or registry._LOADED.pluto; preserves the stack.
    // Retained closures reject use after either owner is retired. No IO is
    // installed; callers may write/read the returned bytes via isolated IO.
    void install(lua_State* state);
    // Transient C++ work is released after success, error, or Lua longjmp.
    std::size_t owned_work_bytes() const;

    // Recognize a complete standalone data table using the same bounded LE32/LE64
    // reader as unpersist. No host permanents or installed Lua globals are used.
    static bool is_native_saved_table(std::string_view bytes);

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};
}
