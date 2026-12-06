// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace selenis::detail {
struct WaveChunkLayout {
    std::size_t data_position = 0, data_size = 0;
};
inline std::uint32_t wave_u32(std::string_view bytes, std::size_t position) noexcept {
    std::uint32_t value = 0;
    for (unsigned i = 0; i != 4; ++i)
        value |= static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[position + i])) << (8 * i);
    return value;
}
// Inspect the entire top-level layout before a decoder may stop at data.
// Metadata bodies remain opaque; no body or metadata table is copied.
inline WaveChunkLayout inspect_wave_chunks(std::string_view bytes) {
    if (bytes.size() < 12 || bytes.substr(0, 4) != "RIFF" || bytes.substr(8, 4) != "WAVE"
        || wave_u32(bytes, 4) != bytes.size() - 8)
        throw std::invalid_argument("WAV requires a complete little-endian RIFF/WAVE input");
    WaveChunkLayout result;
    bool format_seen = false, data_seen = false;
    std::size_t position = 12, count = 0;
    while (position != bytes.size()) {
        if (++count > 4096)
            throw std::length_error("WAV top-level chunk count exceeds 4096");
        if (bytes.size() - position < 8)
            throw std::invalid_argument("WAV has a truncated chunk header");
        const auto id = bytes.substr(position, 4);
        const auto size = static_cast<std::size_t>(wave_u32(bytes, position + 4));
        position += 8;
        const auto remaining = bytes.size() - position;
        const auto padding = size % 2;
        if (size > remaining || padding > remaining - size)
            throw std::invalid_argument("WAV has a truncated chunk or missing padding");
        if (id == "fmt ") {
            if (format_seen || data_seen || (size != 16 && size != 18))
                throw std::invalid_argument("WAV requires one supported fmt chunk before data");
            format_seen = true;
        } else if (id == "data") {
            if (!format_seen || data_seen)
                throw std::invalid_argument("WAV requires one data chunk after fmt");
            result.data_position = position;
            result.data_size = size;
            data_seen = true;
        }
        position += size + padding;
    }
    if (!format_seen || !data_seen)
        throw std::invalid_argument("WAV requires fmt and data chunks");
    return result;
}
} // namespace selenis::detail
