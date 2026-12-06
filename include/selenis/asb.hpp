// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include "identifier_policy.hpp"
#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {
struct AsbDocument {
    std::string source;
    std::size_t serialized_record_count = 0;
    std::vector<ScriptTag> blocks;
    // Absolute offsets of kind scalars for blocks only; labels do not add blocks.
    std::vector<std::size_t> record_offsets;
    std::map<std::string, std::size_t> labels;
};

// Owned bounded subset: 9..8 MiB bytes, ASB/zero/zero, <=4096 records, kinds 0/1.
// Declared names/keys/labels: 1..128 bytes; published C prefixes must be nonempty
// and contain no ASCII controls. Full declared extents are consumed and bounded.
// strict_utf8 (default) also requires valid Unicode scalars; bounded_bytes
// explicitly retains non-UTF-8 high bytes. The policy is fixed for this decode.
// Declared values: 0..16 KiB bytes. Only the C prefix is published; its text
// policy also allows ASCII HT/CR/LF. Every field needs its final NUL terminator.
// No transcoding, normalization or legacy-encoding detection; lengths are bytes.
// Source remains printable ASCII and an ordinary normalized resource key.
// Retained payload (including repeated block source copies) is bounded to 16 MiB.
// Malformed/unsupported input throws invalid_argument; budgets throw length_error.
// No Lua, variable expansion, command execution, cache or scheduler side effects.
AsbDocument decode_asb(std::string_view bytes, std::string_view source_key,
                       IdentifierPolicy policy = IdentifierPolicy::strict_utf8);
}
