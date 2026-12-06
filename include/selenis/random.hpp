// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <random>

namespace selenis {
class RandomGenerator {
public:
    static constexpr std::uint32_t default_seed = 5489;
    static constexpr std::uint32_t maximum = 65535;
    explicit RandomGenerator(std::uint32_t seed = default_seed) : generator_(seed) {}
    std::uint32_t next();
private:
    friend class PortableRandomAccess;
    std::mt19937 generator_;
};
}
