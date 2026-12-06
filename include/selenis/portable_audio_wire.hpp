// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "portable_audio.hpp"
#include <string_view>

namespace selenis {
// Original Audio-domain little-endian framing, independent of native saves and
// the Slot envelope. Resource records retain their resolved key and encoded/PCM
// identities; resource bytes are read and decoded by the owning Runtime.
// Wire/DTO v2 appends presence:u8 and, when present, start_time:LE-u32 to
// each retained track after its optional play ramp. V1 retains its exact old
// layout and decodes every playback-origin clock as unknown. A v1 producer
// rejects new clock fields. Neither version can establish the outer clock's
// identity; joint Runtime validation precedes resource IO and publication.
struct PortableAudioWireLimits {
    // Valid framing needs at most logical_payload + 24 bytes. Reserve the
    // complete fixed header so the DTO's original maximum remains reachable.
    static constexpr std::size_t maximum_wire_bytes = PortableAudioLimits::maximum_payload_bytes + 56;
    std::size_t wire_bytes = maximum_wire_bytes;
    PortableAudioLimits state;
};
std::string encode_portable_audio_state(const PortableAudioState& state,
    PortableAudioWireLimits limits = {});
// Complete fixed-table/borrowed preflight precedes owning DTO allocations.
// Keep input immutable for this call. No IO, decoder, device or publication.
// Cross-domain sound IDs/clocks and destination resource binding remain the
// owning Runtime's responsibility after every required domain is decoded.
PortableAudioState decode_portable_audio_state(std::string_view bytes,
    PortableAudioWireLimits limits = {});
}
