// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "portable_random.hpp"

namespace selenis {
// Original LE RNG-domain framing, not a native save or cross-library adapter.
// The accepted provider remains portable_random_representation() exactly.
struct PortableRandomWireLimits {
    static constexpr std::size_t maximum_wire_bytes = 8192;
    std::size_t wire_bytes = maximum_wire_bytes;
    PortableRandomLimits state;
};
std::string encode_portable_random_state(const PortableRandomState& state,
    PortableRandomWireLimits limits = {});
// Complete fixed/borrowed preflight validates 624 words, nonzero state, final
// cursor and both budgets before constructing the owning canonical text DTO.
// No advance, seed, IO or publication. Keep input immutable during this call.
PortableRandomState decode_portable_random_state(std::string_view bytes,
    PortableRandomWireLimits limits = {});
}
