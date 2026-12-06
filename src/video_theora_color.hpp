// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>

namespace selenis::detail {
// The layer player interprets the luma byte directly and shares one chroma
// sample across each visible 2x2 cell. Packed output is straight RGBA.
struct TheoraLayerChroma {
    int red, green, blue;

    static constexpr int round_q16(int value) noexcept {
        // The chroma products are smaller than 256 in Q16 magnitude. Bias
        // into the positive range so rounding is portable in C++17.
        return ((value + 256 * 65536 + 32768) >> 16) - 256;
    }
    static constexpr TheoraLayerChroma from(int cb, int cr) noexcept {
        const int u = cb - 128, v = cr - 128;
        return {round_q16(91881 * v), round_q16(-22553 * u - 46802 * v), round_q16(116130 * u)};
    }
    void store(std::uint8_t* dst, int y) const noexcept {
        dst[0] = static_cast<std::uint8_t>(std::clamp(y + red, 0, 255));
        dst[1] = static_cast<std::uint8_t>(std::clamp(y + green, 0, 255));
        dst[2] = static_cast<std::uint8_t>(std::clamp(y + blue, 0, 255));
        dst[3] = 255;
    }
};

inline void write_theora_layer_rgba(std::uint8_t* rgba, int width, int height,
        const std::uint8_t* const planes[], const int strides[]) {
    const int chroma_width = width / 2 + width % 2;
    for (int i = 0; i < 3; ++i) {
        const int required = i == 0 ? width : chroma_width;
        if (!planes[i] || (strides[i] > -required && strides[i] < required))
            throw std::invalid_argument("invalid Theora layer plane");
    }
    for (int row = 0; row < height; ++row) {
        const auto* y = planes[0] + std::ptrdiff_t(row) * strides[0];
        const auto* cb = planes[1] + std::ptrdiff_t(row / 2) * strides[1];
        const auto* cr = planes[2] + std::ptrdiff_t(row / 2) * strides[2];
        auto* dst = rgba + std::size_t(row) * width * 4;
        for (int cell = 0; cell < width / 2; ++cell) {
            const auto chroma = TheoraLayerChroma::from(cb[cell], cr[cell]);
            chroma.store(dst + 8 * cell, y[2 * cell]);
            chroma.store(dst + 8 * cell + 4, y[2 * cell + 1]);
        }
        if (width % 2) {
            const int cell = width / 2;
            TheoraLayerChroma::from(cb[cell], cr[cell]).store(dst + 8 * cell, y[2 * cell]);
        }
    }
}
}
