// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/resources.hpp"
#include <array>

namespace selenis {
inline bool psb_resource_name(std::string_view name) {
    if (name.size() < 4) return false;
    const auto suffix = name.substr(name.size() - 4);
    return suffix[0] == '.' && (suffix[1] == 'p' || suffix[1] == 'P') &&
            (suffix[2] == 's' || suffix[2] == 'S') && (suffix[3] == 'b' || suffix[3] == 'B');
}

// Discovery reads only the winning archive prefix. Full model validation, decryption
// and texture admission remain the responsibility of createEmoteLayer.
inline bool supported_psb_resource_header(const ResourceStream& stream) {
    std::array<std::uint8_t, 8> header{};
    if (stream.size() < header.size() ||
        stream.read_at(0, header.data(), header.size()) != header.size()) return false;
    if (header[0] != 'P' || header[1] != 'S' || header[2] != 'B' ||
        header[3] != 0 || header[5] != 0) return false;
    const unsigned version = header[4];
    const unsigned flags = header[6] | (unsigned(header[7]) << 8);
    if (version == 2) return stream.size() >= 40;
    if (version != 3 && version != 4) return false;
    return (!flags || (flags & 3u)) && stream.size() >= (version == 3 ? 44u : 56u);
}
}
