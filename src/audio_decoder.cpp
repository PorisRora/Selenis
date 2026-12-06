// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/audio_decoder.hpp"
#include "wave_chunks.hpp"

#define DR_WAV_NO_STDIO
#define DR_WAV_IMPLEMENTATION
#include "dr_wav.h"

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace selenis {
namespace {

class WaveReader {
public:
    drwav value{};
    bool initialized = false;

    ~WaveReader() { if (initialized) drwav_uninit(&value); }
    WaveReader() = default;
    WaveReader(const WaveReader&) = delete;
    WaveReader& operator=(const WaveReader&) = delete;
};

void inspect_format(const drwav& wav) {
    if (wav.container != drwav_container_riff || wav.fmt.formatTag != DR_WAVE_FORMAT_PCM
        || wav.translatedFormatTag != DR_WAVE_FORMAT_PCM || wav.bitsPerSample != 16
        || (wav.channels != 1 && wav.channels != 2) || wav.sampleRate < 1 || wav.sampleRate > 192000)
        throw std::invalid_argument("WAV requires RIFF PCM16, one/two channels and sample rate 1..192000");
    if (wav.fmt.blockAlign != wav.channels * 2 || wav.fmt.avgBytesPerSec != wav.sampleRate * wav.channels * 2
        || wav.fmt.extendedSize != 0)
        throw std::invalid_argument("invalid PCM16 WAV format alignment, byte rate or extension");
}

std::size_t sample_count(const drwav& wav, AudioDecodeLimits limits) {
    if (!wav.totalPCMFrameCount)
        throw std::invalid_argument("WAV contains no complete PCM frames");
    if (wav.totalPCMFrameCount > limits.maximum_frames
        || wav.totalPCMFrameCount > std::numeric_limits<std::size_t>::max() / wav.channels)
        throw std::length_error("WAV frame or sample-count limit exceeded");
    const auto samples = static_cast<std::size_t>(wav.totalPCMFrameCount) * wav.channels;
    if (samples > limits.maximum_pcm_bytes / sizeof(std::int16_t)
        || samples > std::numeric_limits<std::size_t>::max() / sizeof(std::int16_t)
        || samples > std::vector<std::int16_t>().max_size())
        throw std::length_error("WAV decoded PCM byte or allocation limit exceeded");
    return samples;
}

} // namespace

PcmSound decode_wave_pcm16(std::string_view bytes, AudioDecodeLimits limits) {
    static_assert(sizeof(std::int16_t) == sizeof(drwav_int16));
    if (!limits.maximum_encoded_bytes || !limits.maximum_frames || !limits.maximum_pcm_bytes)
        throw std::invalid_argument("audio decode limits must be positive");
    if (bytes.size() > limits.maximum_encoded_bytes)
        throw std::length_error("WAV encoded byte limit exceeded");

    // dr_wav tolerates bad RIFF lengths and clamps partial/truncated data. Check
    // its original chunk extents before allocating or publishing decoded PCM.
    const auto chunks = detail::inspect_wave_chunks(bytes);
    WaveReader reader;
    if (!drwav_init_memory(&reader.value, bytes.data(), bytes.size(), nullptr))
        throw std::invalid_argument("invalid or truncated WAV chunk structure");
    reader.initialized = true;
    inspect_format(reader.value);
    const auto samples = sample_count(reader.value, limits);
    if (chunks.data_size != samples * sizeof(std::int16_t)
        || chunks.data_size != reader.value.dataChunkDataSize
        || chunks.data_position != reader.value.dataChunkDataPos)
        throw std::invalid_argument("WAV requires intact chunks and one complete PCM data chunk");

    PcmSound result;
    result.sample_rate = reader.value.sampleRate;
    result.channels = reader.value.channels;
    result.samples.resize(samples);
    if (result.samples.capacity() > limits.maximum_pcm_bytes / sizeof(std::int16_t))
        throw std::length_error("WAV allocated PCM capacity exceeds storage budget");
    if (drwav_read_pcm_frames_s16(&reader.value, reader.value.totalPCMFrameCount,
            result.samples.data()) != reader.value.totalPCMFrameCount
        || reader.value.bytesRemaining != 0)
        throw std::invalid_argument("incomplete WAV decode is an error, not normal EOF");
    drwav_int16 after[2]{};
    if (drwav_read_pcm_frames_s16(&reader.value, 1, after) != 0)
        throw std::invalid_argument("WAV decoder consumed more frames than declared");
    return result;
}

PcmSound convert_pcm16_for_output(PcmSound sound, std::uint32_t output_sample_rate,
                                AudioDecodeLimits limits) {
    if (!limits.maximum_frames || !limits.maximum_pcm_bytes || !limits.maximum_conversion_bytes)
        throw std::invalid_argument("PCM conversion limits must be positive");
    if (sound.windowed && (!sound.valid_window() || sound.sample_rate!=output_sample_rate))
        throw std::invalid_argument("a Vorbis playback reader is already configured for its output format");
    if ((sound.channels != 1 && sound.channels != 2)
        || !sound.sample_rate || sound.sample_rate > 192000
        || !output_sample_rate || output_sample_rate > 192000
        || sound.samples.size() % sound.channels != 0
        || (sound.loop_start_frame && sound.loop_start_frame >= sound.frames()))
        throw std::invalid_argument("PCM conversion requires whole mono/stereo frames and rates 1..192000");
    const auto input_frames = sound.frames();
    if (input_frames > limits.maximum_frames
        || sound.samples.capacity() > limits.maximum_pcm_bytes / sizeof(std::int16_t)
        || sound.samples.capacity() > limits.maximum_conversion_bytes / sizeof(std::int16_t))
        throw std::length_error("PCM conversion input frame/storage budget exceeded");
    if (sound.sample_rate == output_sample_rate) return sound;
    if (input_frames > std::numeric_limits<std::uint64_t>::max() / output_sample_rate)
        throw std::length_error("PCM conversion duration extent overflow");
    const auto duration = static_cast<std::uint64_t>(input_frames) * output_sample_rate;
    const auto frames = duration / sound.sample_rate + (duration % sound.sample_rate != 0);
    if (frames > limits.maximum_frames
        || frames > std::numeric_limits<std::size_t>::max() / sound.channels
        || frames > std::numeric_limits<std::uint64_t>::max() / sound.sample_rate)
        throw std::length_error("PCM conversion output frame/phase budget exceeded");
    const auto count = static_cast<std::size_t>(frames) * sound.channels;
    const auto input_bytes = sound.samples.capacity() * sizeof(std::int16_t);
    if (count > limits.maximum_pcm_bytes / sizeof(std::int16_t)
        || count > (limits.maximum_conversion_bytes - input_bytes) / sizeof(std::int16_t)
        || count > sound.samples.max_size())
        throw std::length_error("PCM conversion output/peak storage budget exceeded");

    PcmSound result;
    result.sample_rate = output_sample_rate;
    result.channels = sound.channels;
    if (sound.loop_start_frame) {
        const auto start = std::uint64_t(sound.loop_start_frame) * output_sample_rate;
        result.loop_start_frame = static_cast<std::size_t>(start / sound.sample_rate
            + (start % sound.sample_rate != 0));
        if (result.loop_start_frame >= frames)
            throw std::invalid_argument("converted PCM continuation has no complete loop frame");
    }
    result.samples.resize(count);
    if (result.samples.capacity() > limits.maximum_pcm_bytes / sizeof(std::int16_t)
        || result.samples.capacity() > (limits.maximum_conversion_bytes - input_bytes) / sizeof(std::int16_t))
        throw std::length_error("PCM conversion allocated capacity exceeds storage budget");
    // Integer phase avoids accumulating float drift across a long decoded track.
    for (std::size_t frame = 0; frame < frames; ++frame) {
        const auto phase = static_cast<std::uint64_t>(frame) * sound.sample_rate;
        const auto source = static_cast<std::size_t>(phase / output_sample_rate);
        const auto next = std::min(source + 1, input_frames - 1);
        const auto fraction = static_cast<std::int64_t>(phase % output_sample_rate);
        for (std::size_t channel = 0; channel < sound.channels; ++channel) {
            const auto a = sound.samples[source * sound.channels + channel];
            const auto b = sound.samples[next * sound.channels + channel];
            const auto value = static_cast<std::int64_t>(a) * (output_sample_rate - fraction)
                + static_cast<std::int64_t>(b) * fraction;
            const auto half = output_sample_rate / 2;
            const auto rounded = value < 0 ? -((-value + half) / output_sample_rate)
                                          : (value + half) / output_sample_rate;
            result.samples[frame * sound.channels + channel] = static_cast<std::int16_t>(rounded);
        }
    }
    return result;
}

} // namespace selenis
