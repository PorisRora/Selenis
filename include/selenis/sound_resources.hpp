// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "portable_audio.hpp"
#include "resources.hpp"
#include <stdexcept>

namespace selenis {
class SoundResourceDecodeError : public std::invalid_argument {
public:
    using std::invalid_argument::invalid_argument;
};
class SoundResourceNotFoundError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};
struct ResolvedSoundResource {
    PcmSound pcm;
    AudioSourceDescriptor source;
};
// The owner expands/filter/parses the command and resolves MagicPaths first.
// Try the exact key, then append .ogg, .OGG, .wav, .WAV in that order. Decode
// rejection may try the next candidate; IO, allocation and budget failures do
// not. The descriptor identifies the exact encoded file that decoded.
// Materialized callers receive the digest immediately. Playback captures it
// on demand for Portable export/import. Live decoding reads in <=64KiB chunks.
// Immutable sources can pin the read-only stream for a later digest without
// retaining an extra encoded buffer. Mutable sources share the owned input
// with playback. Preparation charges owned encoded capacity (+NUL), decoder
// workspace and actual PCM capacities; retained buffers count as live storage.
// No slots, callbacks, device access or rollback of an owner's prior retirement.
enum class SoundResourceContinuation { discover, single_file };
enum class SoundResourceStorage { materialized, playback };
ResolvedSoundResource resolve_sound_resource(const Resources& resources,
    std::string_view resolved_key, std::uint32_t output_sample_rate, bool loop,
    AudioDecodeLimits limits = {}, AudioPreparationBudget preparation = {},
    SoundResourceContinuation continuation = SoundResourceContinuation::discover,
    SoundResourceStorage storage = SoundResourceStorage::materialized);
}
