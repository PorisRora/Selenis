// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/random.hpp"

namespace selenis {
std::uint32_t RandomGenerator::next() {
    // Preserve the observed default-range modulo; uniform_int_distribution consumes differently.
    return static_cast<std::uint32_t>(generator_()) % (maximum + 1);
}
}
