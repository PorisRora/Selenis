// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/audio.hpp"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace selenis {
enum class AudioFadeParameter { gain, pan, stop_gain };
enum class AudioFadeCompletion { keep_playing, stop, retire };
using AudioFadeId = std::uint64_t;
enum class AudioFadePhase { reserved, active };
struct AudioFadeRegistration {
    AudioFadeId id = 0;
    AudioHandle handle = 0;
    AudioFadeParameter parameter = AudioFadeParameter::gain;
    std::int32_t from = 0, to = 0, current = 0;
    std::uint32_t duration = 0, start = 0, end = 0;
    AudioFadeCompletion completion = AudioFadeCompletion::keep_playing;
    AudioFadePhase phase = AudioFadePhase::reserved;
};
struct AudioFadeSample {
    AudioHandle handle = 0;
    AudioFadeParameter parameter = AudioFadeParameter::gain;
    std::int32_t value = 0;
    bool finished = false;
    AudioFadeCompletion completion = AudioFadeCompletion::keep_playing;
    AudioFadeId id = 0;
};

// Pure owner-driven state. The caller supplies current raw values and applies
// samples to the actual captured audio handle, never a replacement name.
class AudioFades {
public:
    static constexpr std::size_t default_maximum_fades = 128;
    explicit AudioFades(std::size_t maximum_fades = default_maximum_fades);
    std::size_t pending() const noexcept { return fades_.size(); }
    // Real owner/vector capacities; excludes allocator bookkeeping. Pure query.
    std::size_t metadata_bytes() const noexcept;
    std::optional<std::uint32_t> clock() const noexcept { return now_; }
    // Positive int32 duration only; start is anchored by the first advance,
    // with zero retained as the native uninitialized start sentinel.
    // Hidden stop_gain requires from=0..1000, to=0 and stop/retire completion;
    // it shares the curve budget but replaces only the captured hidden group.
    AudioFadeId schedule(AudioHandle handle, AudioFadeParameter parameter,
                  std::int32_t from, std::int32_t to, std::uint32_t duration,
                  AudioFadeCompletion completion = AudioFadeCompletion::keep_playing);
    // Owner-local registration IDs are never reused, including after replacement.
    // Queries read the existing active receiver before the reserved one. They
    // neither allocate nor advance a clock or mutate the PCM track.
    std::optional<AudioFadeRegistration> query(AudioFadeId id) const noexcept;
    // Empty isolated candidate only. Carry the live high-water mark so Runtime
    // replacement cannot reissue a retired/external numeric registration ID.
    void prepare_registration_adoption(const AudioFades& live);
    // Changes only the endpoint of the existing receiver. Current output,
    // phase, identity and timing remain unchanged until an explicit advance.
    // A missing/retired ID returns false. Hidden stop endpoints remain zero.
    bool edit_target(AudioFadeId id, std::int32_t to);
    void cancel(AudioHandle handle, AudioFadeParameter parameter) noexcept;
    void cancel(AudioHandle handle) noexcept;
    void clear() noexcept;
    // Nondecreasing uint32 clock while fades are active, no wrap. An empty
    // state has no clock epoch. Output allocation and deadline
    // preflight precede mutation. No callbacks, IO or automatic PCM consumption.
    std::vector<AudioFadeSample> advance(std::uint32_t now);
private:
    friend class PortableAudioAccess;
    struct Fade {
        AudioHandle handle;
        AudioFadeParameter parameter;
        std::int32_t from, to;
        std::uint32_t duration, start = 0, end = 0;
        AudioFadeCompletion completion = AudioFadeCompletion::keep_playing;
        AudioFadeId id = 0;
        AudioFadePhase phase = AudioFadePhase::reserved;
        std::int32_t current = 0;
    };
    std::size_t maximum_fades_;
    std::vector<Fade> fades_;
    std::optional<std::uint32_t> now_;
    AudioFadeId next_id_ = 1; // Zero means the ID space is exhausted.
};
}
