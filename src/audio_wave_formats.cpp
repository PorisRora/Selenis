// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/audio_wave_formats.hpp"
#include "wave_chunks.hpp"
#define DR_WAV_NO_STDIO
#include "dr_wav.h"
#include <limits>
#include <stdexcept>

namespace selenis {
namespace {
class WaveReader {
public:
    drwav value{};
    bool initialized = false;
    WaveReader() = default;
    ~WaveReader() { if (initialized) drwav_uninit(&value); }
    WaveReader(const WaveReader&) = delete;
    WaveReader& operator=(const WaveReader&) = delete;
};
std::size_t inspect_format(const drwav& wav) {
    const bool integer = wav.fmt.formatTag == DR_WAVE_FORMAT_PCM
        && wav.translatedFormatTag == DR_WAVE_FORMAT_PCM
        && (wav.bitsPerSample == 8 || wav.bitsPerSample == 16
            || wav.bitsPerSample == 24 || wav.bitsPerSample == 32);
    const bool floating = wav.fmt.formatTag == DR_WAVE_FORMAT_IEEE_FLOAT
        && wav.translatedFormatTag == DR_WAVE_FORMAT_IEEE_FLOAT && wav.bitsPerSample == 32;
    if (wav.container != drwav_container_riff || (!integer && !floating)
        || (wav.channels != 1 && wav.channels != 2) || wav.sampleRate < 1 || wav.sampleRate > 192000)
        throw std::invalid_argument("WAV requires RIFF PCM8/16/24/32 or float32, mono/stereo, rate 1..192000");
    const auto frame_bytes = static_cast<std::size_t>(wav.channels) * (wav.bitsPerSample / 8);
    if (wav.fmt.blockAlign != frame_bytes || wav.fmt.avgBytesPerSec != wav.sampleRate * frame_bytes
        || wav.fmt.extendedSize != 0)
        throw std::invalid_argument("invalid WAV alignment, byte rate or nonzero format extension");
    return frame_bytes;
}
std::size_t sample_count(const drwav& wav, AudioDecodeLimits limits) {
    if (!wav.totalPCMFrameCount)
        throw std::invalid_argument("WAV contains no complete PCM frames");
    if (wav.totalPCMFrameCount > limits.maximum_frames
        || wav.totalPCMFrameCount > std::numeric_limits<std::size_t>::max() / wav.channels)
        throw std::length_error("WAV frame or sample-count limit exceeded");
    const auto count = static_cast<std::size_t>(wav.totalPCMFrameCount) * wav.channels;
    if (count > limits.maximum_pcm_bytes / sizeof(std::int16_t)
        || count > std::numeric_limits<std::size_t>::max() / sizeof(std::int16_t)
        || count > std::vector<std::int16_t>().max_size())
        throw std::length_error("WAV decoded PCM byte or allocation limit exceeded");
    return count;
}
}

PcmSound decode_wave_pcm16_supported_formats(std::string_view bytes, AudioDecodeLimits limits) {
    static_assert(sizeof(std::int16_t) == sizeof(drwav_int16));
    if (!limits.maximum_encoded_bytes || !limits.maximum_frames || !limits.maximum_pcm_bytes)
        throw std::invalid_argument("audio decode limits must be positive");
    if (bytes.size() > limits.maximum_encoded_bytes)
        throw std::length_error("WAV encoded byte limit exceeded");
    const auto chunks = detail::inspect_wave_chunks(bytes);
    WaveReader reader;
    if (!drwav_init_memory(&reader.value, bytes.data(), bytes.size(), nullptr))
        throw std::invalid_argument("invalid or truncated WAV chunk structure");
    reader.initialized = true;
    const auto frame_bytes = inspect_format(reader.value);
    // Reject dr_wav's tolerant partial-frame clamping before output allocation.
    if (!chunks.data_size || chunks.data_size % frame_bytes != 0
        || chunks.data_size != reader.value.dataChunkDataSize
        || chunks.data_position != reader.value.dataChunkDataPos
        || chunks.data_size / frame_bytes != reader.value.totalPCMFrameCount)
        throw std::invalid_argument("WAV requires intact chunks and one complete data chunk");
    const auto count = sample_count(reader.value, limits);
    PcmSound result;
    result.sample_rate = reader.value.sampleRate;
    result.channels = reader.value.channels;
    result.samples.resize(count);
    if (result.samples.capacity() > limits.maximum_pcm_bytes / sizeof(std::int16_t))
        throw std::length_error("WAV allocated PCM capacity exceeds storage budget");
    if (drwav_read_pcm_frames_s16(&reader.value, reader.value.totalPCMFrameCount, result.samples.data())
            != reader.value.totalPCMFrameCount || reader.value.bytesRemaining != 0)
        throw std::invalid_argument("incomplete WAV decode is an error, not normal EOF");
    drwav_int16 after[2]{};
    if (drwav_read_pcm_frames_s16(&reader.value, 1, after) != 0)
        throw std::invalid_argument("WAV decoder consumed more frames than declared");
    return result;
}
}
