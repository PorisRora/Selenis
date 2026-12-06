// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include "scripts.hpp"
#include "variables.hpp"
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {
struct MacroInvocation {
    std::string file;
    // Final expanded invocation, with its complete owning parameter/source data.
    ScriptTag block;
};

// Original bounded macro-file search, not inline structural macro rewriting.
class MacroCommands {
public:
    explicit MacroCommands(IdentifierPolicy policy = IdentifierPolicy::strict_utf8);
    using Lookup = std::function<std::optional<std::string>(
        std::string_view file, std::string_view label)>;
    static constexpr std::size_t maximum_files = 64;
    static constexpr std::size_t maximum_bytes = 16 * 1024;
    // Final expanded fields; no second dollar-prefix pass. Only file is consumed.
    // Absent/empty means the current-file sentinel; nonempty IDs are ASCII/no NUL.
    // Exact duplicate add does not change search precedence.
    bool add(const ScriptTag& command);
    bool remove(const ScriptTag& command);
    const std::vector<std::string>& files() const noexcept { return files_; }
    std::size_t byte_count() const noexcept;
    // Owns the block and list before callbacks. Last added file is tried first.
    // Lookup resolves the empty current-file sentinel and returns a canonical
    // registered ID with this label; nullopt continues the search.
    // Loading effects and exceptions belong to the embedding callback.
    std::optional<MacroInvocation> resolve(const ScriptTag& final_block,
                                           const Lookup& lookup) const;
private:
    IdentifierPolicy identifier_policy_;
    std::vector<std::string> files_;
};

// Stage ordinary call/FIFO/local scope and every parameter as a String.
// False target miss or a C++ exception leaves all three live states unchanged.
// Requires the existing ordinary running state; return uses the scheduler API.
// No IO, Lua, new expansion pass, active-macro metadata or checkpoint registry.
bool enter_macro(const MacroInvocation& invocation, ScriptScheduler& scheduler,
                 CommandQueue& queue, VariableStore& variables,
                 IdentifierPolicy policy = IdentifierPolicy::strict_utf8);
}
