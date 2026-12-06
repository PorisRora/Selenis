// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace selenis::detail {
inline void xor_pf8_payload(void* destination, std::size_t bytes,
                            const std::array<unsigned char, 20>& mask,
                            std::uint64_t member_offset) noexcept {
    auto* data = static_cast<unsigned char*>(destination);
    const auto phase = static_cast<std::size_t>(member_offset % mask.size());
    constexpr std::size_t block_bytes = 160;
    if (bytes >= block_bytes) {
        std::array<std::uint64_t, block_bytes / sizeof(std::uint64_t)> words;
        auto* expanded = reinterpret_cast<unsigned char*>(words.data());
        const auto first = mask.size() - phase;
        std::memcpy(expanded, mask.data() + phase, first);
        std::memcpy(expanded + first, mask.data(), phase);
        for (std::size_t i = mask.size(); i < block_bytes; i += mask.size())
            std::memcpy(expanded + i, expanded, mask.size());

        // Each block is a whole number of mask periods. memcpy keeps word
        // accesses defined for unaligned buffers and either byte order.
        do {
            for (std::size_t i = 0; i < words.size(); ++i) {
                auto* block = data + i * sizeof(std::uint64_t);
                std::uint64_t value;
                std::memcpy(&value, block, sizeof(value));
                value ^= words[i];
                std::memcpy(block, &value, sizeof(value));
            }
            data += block_bytes;
            bytes -= block_bytes;
        } while (bytes >= block_bytes);
    }
    for (std::size_t i = 0; i < bytes; ++i)
        data[i] ^= mask[(phase + i) % mask.size()];
}
} // namespace selenis::detail
