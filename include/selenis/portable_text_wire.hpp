// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "portable_text.hpp"
#include <string_view>

namespace selenis {
// Original Text-domain framing, not the native save format. Images retain their
// shared archive IDs; exact encoded font faces remain inside Text domain 3.
struct PortableTextWireLimits {
    static constexpr std::size_t maximum_wire_bytes = 288 * 1024 * 1024;
    std::size_t wire_bytes = maximum_wire_bytes;
    TextLayersLimits state;
    PortableImageLimits images;
};
// Pure catalog admission precedes serialization; resource records require no
// resource read or reconstructed pixels. The outer slot owns integrity checks.
std::string encode_portable_text_state(const PortableTextState& state,
    const PortableImages& catalog, PortableTextWireLimits limits = {});
// Input/catalog must remain immutable during both passes. Complete borrowed
// field/count/reference/budget preflight precedes owning DTO construction.
// Decoding loads no font/image, calls no callback and publishes no live owner.
PortableTextState decode_portable_text_state(std::string_view bytes,
    const PortableImages& catalog, PortableTextWireLimits limits = {});
} // namespace selenis
