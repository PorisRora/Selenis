// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include "variables.hpp"
#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {
// Original embedding contract; no native argv grammar or Android parity claimed.
class ExecutableParameters {
public:
    using Entries = std::map<std::string, std::string, std::less<>>;
    static constexpr std::size_t maximum_entries = 128;
    static constexpr std::size_t maximum_name_bytes = 64;
    static constexpr std::size_t maximum_value_bytes = 16384;
    static constexpr std::size_t maximum_bytes = 65536;

    explicit ExecutableParameters(Entries entries = {});
    // Each already-separated argument is exactly key=value; split at the first '='.
    // Duplicate names, flags, positional arguments and raw shell syntax are rejected.
    static ExecutableParameters parse(const std::vector<std::string>& assignments);
    bool contains(std::string_view name) const;
    std::optional<std::string> find(std::string_view name) const;
    const Entries& entries() const noexcept { return entries_; }
    std::size_t size() const noexcept { return entries_.size(); }
    std::size_t byte_count() const noexcept { return bytes_; }

private:
    Entries entries_;
    std::size_t bytes_ = 0;
};

// Queried only at command consumption, once; returns an owned, validated snapshot.
// Empty function means unsupported. Explicit empty snapshot means no named inputs.
// Providers must not mutate/reenter the store/Runtime or invoke Lua longjmp.
using ExecutableParametersQuery = std::function<ExecutableParameters()>;

// Exact final var system=get_exe_parameter; writes String name.<key> atomically.
// Existing omitted keys are retained (merge policy); no root/.size value invented.
// Return the number of supplied fields, including explicitly empty String values.
std::size_t execute_executable_parameters(
    VariableStore& store, const ScriptTag& tag,
    const ExecutableParametersQuery& provider = {});
}
