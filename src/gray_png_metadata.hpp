// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <stdexcept>
#include <string_view>

namespace selenis::detail {
// Call only after the common PNG decoder has validated the encoded stream.
// Source metadata, rather than RGBA alpha or equal RGB, defines this format0
// admission subset shared by ordinary masks and rule masks.
inline bool opaque_gray8_png(std::string_view encoded) {
    if (encoded.size() < 33 || static_cast<unsigned char>(encoded[24]) != 8
        || static_cast<unsigned char>(encoded[25]) != 0) return false;
    for (std::size_t position = 8; position <= encoded.size() - 12;) {
        const auto* data = reinterpret_cast<const unsigned char*>(encoded.data() + position);
        const auto bytes = (std::size_t(data[0]) << 24) | (std::size_t(data[1]) << 16)
            | (std::size_t(data[2]) << 8) | data[3];
        if (bytes > encoded.size() - position - 12)
            throw std::logic_error("validated grayscale PNG returned an inconsistent chunk extent");
        const auto type = encoded.substr(position + 4,4);
        if (type == "tRNS") return false;
        if (type == "IEND") break;
        position += bytes + 12;
    }
    return true;
}
} // namespace selenis::detail
