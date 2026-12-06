// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/commands.hpp"
#include "selenis/contracts.hpp"
#include <functional>
#include <map>
#include <set>
#include <thread>

namespace selenis {
using ConfiguredRawKeyQuery = std::function<bool(std::int32_t, KeyQuery)>;
enum class KeyConfigResult { applied, missing_role };

// Logical roles are separate from Lua numeric keys and the raw event registry.
class KeyConfiguration final {
public:
    using Snapshot = std::map<std::int32_t, std::set<std::int32_t>>;
    static constexpr std::size_t maximum_roles = 256;
    static constexpr std::size_t maximum_bindings = 4096;
    KeyConfiguration(); // Pinned Android ARM64 Rev3294 constructor assignments.
    KeyConfiguration(const KeyConfiguration&) = delete;
    KeyConfiguration& operator=(const KeyConfiguration&) = delete;
    KeyConfiguration(KeyConfiguration&&) = delete;
    KeyConfiguration& operator=(KeyConfiguration&&) = delete;

    KeyConfigResult configure(const ScriptTag& expanded_block);
    void replace(std::int32_t role, const std::set<std::int32_t>& raw_keys);
    void assign(std::int32_t role, std::int32_t raw_key);
    void remove(std::int32_t role);
    std::set<std::int32_t> bindings(std::int32_t role) const;
    Snapshot snapshot() const;
    // Validate/copy before replacing the complete role map. No input queries.
    void restore_snapshot(const Snapshot& snapshot);
    bool can_swap(const KeyConfiguration& other) const noexcept;
    // Requires can_swap: same construction thread, neither owner querying.
    // The construction-thread identity belongs to the object and is retained.
    void swap(KeyConfiguration& other) noexcept;
    friend void swap(KeyConfiguration& left, KeyConfiguration& right) noexcept { left.swap(right); }
    bool is_decide(std::int32_t role, const ConfiguredRawKeyQuery& live_query) const;
    bool is_down(std::int32_t role, const ConfiguredRawKeyQuery& live_query) const;
    void require_owner() const;

private:
    void require_mutable() const;
    bool query(std::int32_t role, KeyQuery kind, const ConfiguredRawKeyQuery& live_query) const;
    void validate(const Snapshot& next) const;
    std::thread::id owner_;
    Snapshot roles_;
    mutable bool querying_ = false;
};
}
