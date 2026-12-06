// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/audio_decoder.hpp"

namespace selenis {
// Explicit project extension: little-endian RIFF, PCM 8/16/24/32 or IEEE
// float32, mono/stereo, intact data; complete unknown metadata may occur before
// or after data (at most 4096 top-level chunks). Frozen dr_wav converts to
// owning native-endian PCM16; no resampling, format guessing or device output.
PcmSound decode_wave_pcm16_supported_formats(std::string_view bytes,
                                            AudioDecodeLimits limits = {});
}
