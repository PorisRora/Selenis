// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {

struct AudioStorage {
    std::size_t pcm = 0, encoded = 0, decoder = 0;
    std::size_t total() const noexcept { return pcm + encoded + decoder; }
};
// Resource-backed, absolute-frame reads. Shared checkpoint readers may seek
// independently; no file, Lua or host callback is needed by the mixer.
class WindowedPcm {
public:
    virtual ~WindowedPcm() = default;
    virtual std::size_t frames() const noexcept = 0;
    virtual std::uint16_t channels() const noexcept = 0;
    virtual std::uint32_t sample_rate() const noexcept = 0;
    virtual AudioStorage storage() const noexcept = 0;
    virtual std::string identity_key() const = 0;
    virtual std::shared_ptr<const WindowedPcm> independent() const = 0;
    virtual void read(std::size_t first, std::size_t count, std::int16_t* out) const = 0;
};
struct PcmSound {
    std::uint32_t sample_rate = 0;
    std::uint16_t channels = 0;
    std::vector<std::int16_t> samples;
    // Initial reads start at zero; subsequent loop reads restart here.
    std::size_t loop_start_frame = 0;

    std::shared_ptr<const WindowedPcm> windowed{};
    // Flat playback of a mutable loose resource pins the exact source bytes
    // for a future Portable capture. These bytes count toward live storage.
    std::shared_ptr<const std::string> encoded_source{};
    std::size_t frames() const noexcept { return windowed ? windowed->frames() : channels ? samples.size() / channels : 0; }
    AudioStorage storage() const noexcept {
        return windowed ? windowed->storage() : AudioStorage{
            samples.capacity() * sizeof(std::int16_t), encoded_source ? encoded_source->capacity() + 1 : 0, 0};
    }
    bool valid_window() const noexcept {
        return !windowed || (samples.empty() && channels == windowed->channels() && sample_rate == windowed->sample_rate());
    }
};

struct AudioDecodeLimits {
    std::size_t maximum_encoded_bytes = 64 * 1024 * 1024;
    std::size_t maximum_frames = 16 * 1024 * 1024;
    std::size_t maximum_pcm_bytes = 64 * 1024 * 1024;
    std::size_t maximum_decoder_bytes = 2 * 1024 * 1024;
    // Peak retained input + converted output PCM; codec workspace is separate.
    std::size_t maximum_conversion_bytes = 128 * 1024 * 1024;
};

// Snapshot for serial resource preparation, not a reservation or an RSS limit.
// Includes all service-owned PCM capacities, even stopped/EOF-pending tracks.
// The resolver additionally charges its encoded capacity, codec workspace and
// simultaneous input/output PCM; external provider/history storage is separate.
struct AudioPreparationBudget {
    static constexpr std::size_t default_maximum_bytes = 128 * 1024 * 1024;
    std::size_t resident_pcm_bytes = 0;
    std::size_t maximum_bytes = default_maximum_bytes;
};

// RIFF, PCM16, mono/stereo only; owns the returned interleaved native-endian samples.
// Complete unknown top-level metadata may precede/follow data; all extents,
// padding and the single fmt-before-data pair are checked (at most 4096 chunks).
PcmSound decode_wave_pcm16(std::string_view bytes, AudioDecodeLimits limits = {});

// Owned mono/stereo PCM16, complete frames, rates 1..192000. Integer linear
// interpolation, nearest rounding (ties away from zero), ceil-duration output,
// clamped terminal sample. Equal rates preserve samples/storage exactly.
// This is a bounded project conversion, not a codec or native sample parity.
PcmSound convert_pcm16_for_output(PcmSound sound, std::uint32_t output_sample_rate,
                                AudioDecodeLimits limits = {});

} // namespace selenis
