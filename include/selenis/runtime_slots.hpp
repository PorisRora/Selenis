// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "runtime_slot_state.hpp"
#include "slot_store.hpp"
#include <memory>
#include <string>

namespace selenis {
// Explicit embedding identity and owned storage. Named story slots use BOWS.
// Memory checkpoints support the portable schema and the native BOWS archive.
struct RuntimeSlotOptions {
    SlotCompatibility compatibility;
    RuntimeSlotLimits limits;
    std::shared_ptr<IsolatedFileStore> store; // Optional: memory-only is valid.
    std::string slot_namespace;
    // Pure initialization code for named Lua handlers in a fresh candidate.
    // Loader-time game scripts and arbitrary closures are never deserialized.
    std::string bootstrap_lua;
    std::size_t preparation_bytes = std::size_t(1024) * 1024 * 1024;
    unsigned thumbnail_width = 160, thumbnail_height = 90;
    // Select BOWS v1003 for the memory checkpoint API. Named slots use BOWS.
    bool write_native_bows = false;
    bool selected_directory = false;
};
} // namespace selenis
