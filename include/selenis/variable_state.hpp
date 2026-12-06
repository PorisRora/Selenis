// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "capacity_defaults.hpp"
#include "memory_state.hpp"
#include "values.hpp"
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {
// The native wire stores text, including integer values converted to decimal.
// This model accepts typed source values; decoding returns strings for every entry.
struct VariableState {
    std::set<std::uint8_t> characters; // Opaque native set<char>, not value type codes.
    std::map<std::string, ScriptValue, std::less<>> entries;
    std::vector<VariableState> locals;
};

struct VariableStateLimits {
    static constexpr std::size_t maximum_entries = capacity::entries;
    static constexpr std::size_t maximum_banks = 33;
    static constexpr std::size_t maximum_depth = 33;
    static constexpr std::size_t maximum_name_bytes = 1024;
    static constexpr std::size_t maximum_text_bytes = MemoryStateLimits::maximum_payload_bytes;
    std::size_t entries = maximum_entries;
    std::size_t banks = maximum_banks;
    std::size_t depth = maximum_depth; // Includes the root bank.
    std::size_t name_bytes = maximum_name_bytes;
    std::size_t value_bytes = capacity::variable_bytes;
    std::size_t text_bytes = capacity::variable_bytes;
};

bool variable_state_exports(std::string_view name) noexcept;
bool variable_state_preserves(std::string_view name) noexcept;

// Flat variable-object payload only, without an envelope or surrounding engine state.
// Validation failures leave the supplied writer or reader unchanged.
void write_variable_state(FlatMemoryWriter& writer, const VariableState& state,
                          VariableStateLimits limits = {});
VariableState read_variable_state(FlatMemoryReader& reader, VariableStateLimits limits = {});

// Pure replacement model: preserve old g./s., merge incoming text and replace locals.
// Atomic owned result is project policy; native restoration is incremental.
VariableState restore_variable_state(const VariableState& current, const VariableState& incoming,
                                     VariableStateLimits limits = {});
}
