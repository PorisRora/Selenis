// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace selenis {
struct ConditionalRequest {
    // Empty preserves the already incremented next-index; program_size is EOF.
    std::optional<std::size_t> next_index;
};

// Decimal signed int32 prefix, six ASCII spaces, no digits => 0, stop at NUL.
// No locale, encoding inference, evaluation, or C atoi overflow UB.
// Project policy: >16 KiB throws length_error, overflow throws out_of_range.
std::int32_t conditional_atoi(std::string_view value);
// Receives a validated tag AFTER existing expansion/filter processing. Does not
// rescan dollar passes in final values, mutate a caret, or build a runtime stack.
// Checks the exact command role; no provenance flag or source authorization.
// Validates only a target that is actually taken.
// Negative or >program_size targets throw out_of_range; EOF is accepted.
ConditionalRequest conditional_request(const ScriptTag& expanded_tag, std::size_t program_size);
}
