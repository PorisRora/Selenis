// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/audio_decoder.hpp"
#include <string>

namespace selenis {
// Complete, single-stream Ogg Vorbis to owned PCM16. Decoder workspace,
// encoded input and decoded frames are bounded independently. This project
// entry point eagerly decodes for callers that explicitly request sample storage.
PcmSound decode_ogg_vorbis_pcm16(std::string_view bytes, AudioDecodeLimits limits = {});
// Leave short non-looping clips with the caller. Otherwise take ownership of
// the compressed bytes and prepare a bounded reader without expanding the clip.
bool prepare_vorbis_playback(std::string& encoded, bool force, std::uint32_t output_rate,
    const AudioDecodeLimits& limits, PcmSound& pcm);
PcmSound join_vorbis_playback(PcmSound first, PcmSound second);
}
