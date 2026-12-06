// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "random.hpp"
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace selenis {
// Original Bridge value archive, not an official engine format. The algorithm
// includes RandomGenerator's existing modulo-65536 output policy. The textual
// representation is explicitly bound to a supported standard-library profile;
// it is not an unspecified cross-library C++ object or stream representation.
struct PortableRandomState {
    static constexpr std::uint32_t current_version = 1;
    static constexpr std::string_view algorithm_id = "selenis.mt19937-modulo65536/v1";
    std::uint32_t version = current_version;
    std::string algorithm;
    std::string representation;
    std::string engine_state;
};
struct PortableRandomLimits {
    static constexpr std::size_t maximum_state_bytes = 8192;
    std::size_t state_bytes = maximum_state_bytes;
};
// Empty means this standard-library representation has no accepted adapter.
// No state is exported/imported on an unsupported profile.
std::string_view portable_random_representation() noexcept;
PortableRandomState export_portable_random_state(const RandomGenerator& source,
                                                 PortableRandomLimits limits = {});
// Validates the complete bounded representation, then returns a separate value
// owner. No allocation or parsing remains for a subsequent RandomGenerator move
// assignment in the caller's joint Runtime publication. No IO, seed replay or
// live-source advancement occurs during preparation.
RandomGenerator prepare_portable_random_state(const PortableRandomState& state,
                                              PortableRandomLimits limits = {});
void restore_portable_random_state(RandomGenerator& target, const PortableRandomState& state,
                                  PortableRandomLimits limits = {});
}
