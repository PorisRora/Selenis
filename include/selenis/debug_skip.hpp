// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "scripts.hpp"
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace selenis {
// A binding collects only native number index/line and string label fields.
// Finite conversion and registered-program bounds are project restrictions.
struct DebugSkipRequest {
    std::optional<double> index;
    std::optional<double> line;
    std::optional<std::string> label;
};
enum class DebugSkipSelection { index, line, label };
struct DebugSkipTarget {
    std::int32_t index = 0;
    DebugSkipSelection selected_by = DebugSkipSelection::index;
};
using DebugSkipLabelQuery =
    std::function<std::optional<std::size_t>(std::string_view, std::string_view)>;

// Resolves against actual selected blocks without changing cursor, FIFO or status.
// -1 is the native absent sentinel; index wins, then first exact line, then label.
// Explicit signed indices are independent of the current file extent. Zero disables skipping.
// Not found returns nullopt; a provided label without its real query throws.
std::optional<DebugSkipTarget> resolve_debug_skip(
    const ScriptScheduler& scheduler, const DebugSkipRequest& request,
    const DebugSkipLabelQuery& label_query = {},
    IdentifierPolicy policy = IdentifierPolicy::strict_utf8);

enum class DebugSkipAction { none, release_time_wait, complete };
// Native completion checks occur in states 1/3/4, not during ordinary state 0.
// This decision does not implement serializer reconstruction or callback delivery.
DebugSkipAction debug_skip_action(std::int32_t target,
                                 const ScriptScheduler& scheduler);
}
