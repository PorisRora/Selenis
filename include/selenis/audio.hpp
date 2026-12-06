// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "audio_decoder.hpp"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {
class AudioFades;
class PortableAudioAccess;
class AudioOutput;
class AudioFadeAccess;
class AudioFadeReadAccess;
struct AudioSourceDescriptor;
enum class AudioFadeCompletion;
using AudioHandle = std::uint64_t;
// A synchronous C++ variable lookup. nullopt means the full-id setting is
// absent, so its existing per-instance system gain must remain unchanged.
using AudioSystemGainResolver = std::function<std::optional<std::int32_t>(std::string_view)>;
struct AudioPlaybackOptions {
    bool loop = false;
    // Raw query values; only channel coefficients clamp gain/pan.
    std::int32_t gain = 1000;
    std::int32_t pan = 0;
    // Immediate playback with hidden group -1 ramp 0 -> 1000, not a delay.
    // Zero is immediate full gain; positive int32 milliseconds anchor at tick.
    std::uint32_t fade_in_ms = 0;
    // Actual owner clock sampled at successful PCM playback start. Legacy
    // callers without a clock retain unknown; an engaged zero is the native
    // zero-start sentinel. Mixing and fade ticks never re-anchor this value.
    std::optional<std::uint32_t> start_time = {};
};
struct AudioLimits {
    std::uint32_t output_sample_rate = 48000;
    std::size_t maximum_tracks = 64;
    std::size_t maximum_names = 64;
    std::size_t maximum_pcm_bytes = 64 * 1024 * 1024;
    std::size_t maximum_mix_frames = 4096;
    AudioDecodeLimits decode;
    // Play ramps are track-owned, separate from the external AudioFades budget.
    std::size_t maximum_play_fades = 128;
    // Existing owned PCM plus one prepared candidate; distinct from final live
    // PCM and the per-file decode/conversion limits. Explicit project policy
    // for ordinary resource preparation/direct play; portable restore's live
    // plus candidate peak and external checkpoint owners are separate scopes.
    std::size_t maximum_preparation_bytes = AudioPreparationBudget::default_maximum_bytes;
};
struct SoundInfo {
    std::int32_t playing = 0;
    std::int32_t gain = -1;
    std::int32_t pan = 0;
};
struct AudioStats {
    std::size_t tracks = 0, names = 0, pcm_bytes = 0;
    std::size_t encoded_bytes = 0, decoder_bytes = 0;
    std::size_t decoder_read_failures = 0;
};
struct AudioMixResult {
    std::vector<std::int16_t> stereo;
    std::size_t source_frames_consumed = 0;
};
// Owning same-service state; immutable PCM is retained, not serialized.
class AudioCheckpoint {
public:
    static constexpr std::string_view contract_id = "selenis.audio-checkpoint/v1";
    AudioCheckpoint() = default;
    bool valid() const noexcept { return static_cast<bool>(data_); }
    std::size_t payload_bytes() const noexcept;
private:
    friend class AudioService;
    struct Data;
    std::shared_ptr<const Data> data_;
};
// Explicit serial PCM consumer. No output device, clock simulation or Lua callbacks.
class AudioService {
public:
    static constexpr std::size_t maximum_checkpoint_bytes = 64 * 1024 * 1024;
    explicit AudioService(AudioLimits limits = {});
    // Empty candidate owner only. Preserve the live handle high-water mark so
    // a joint Runtime replacement cannot reissue an externally retained handle.
    void prepare_handle_adoption(const AudioService& live);
    // Keep the transport and clock attached to this service. Only the
    // playback banks are copied into the private owner used for slot replay.
    void copy_playback_from(const AudioService& live);
    void publish_playback_from(AudioService& candidate);
    void stage_playback(AudioService& candidate) noexcept;
    void unstage_playback() noexcept;
    ~AudioService();
    AudioService(const AudioService&) = delete;
    AudioService& operator=(const AudioService&) = delete;
    AudioHandle play(std::string_view id, PcmSound sound, AudioPlaybackOptions options = {});
    // Explicit origin for portable capture; old overloads retain no origin.
    AudioHandle play(std::string_view id, PcmSound sound, AudioPlaybackOptions options,
                     const AudioSourceDescriptor& source);
    // One manager-owned default slot, separate from every printable SE name.
    AudioHandle play_default(PcmSound sound, AudioPlaybackOptions options = {});
    AudioHandle play_default(PcmSound sound, AudioPlaybackOptions options,
                             const AudioSourceDescriptor& source);
    std::optional<AudioHandle> default_handle() const;
    // Ordinary sxfade hands the previous primary to the secondary slot before
    // resource IO. The older secondary is retired, the primary is cleared, and
    // the returned captured handle stays on the existing PCM/EOF consumer.
    // The owner cancels the older secondary's curves/listeners before calling
    // and applies the requested timed Stop to the returned handle after Open.
    std::optional<AudioHandle> begin_default_crossfade();
    std::optional<AudioHandle> secondary_handle() const;
    void clear_default_handle();
    // Ordinary splay retires both slots before IO; this operation clears the
    // secondary slot. External curves/listeners remain owned by the caller.
    void retire_default_secondary();
    void stop(AudioHandle handle);
    void stop_named(std::string_view id);
    // Remove object/PCM immediately, keeping its registered name as stale.
    void retire(AudioHandle handle);
    void retire_named(std::string_view id);
    // Retire both managers' tracks and fades while retaining the attached
    // output, clock and handle high-water marks.
    void reset_playback();
    // Immediate raw group-0 controls, default base 1000; missing handles do nothing.
    void set_gain(AudioHandle handle, std::int32_t gain);
    void set_pan(AudioHandle handle, std::int32_t pan);
    // Native manager base volume and ordinary per-SE system group 1. Raw
    // group-0 gain/pan queries remain unchanged. Defaults and both crossfade
    // slots share one manager base; named SE tracks share the other.
    void set_default_base_gain(std::int32_t gain);
    void set_named_base_gain(std::int32_t gain);
    void set_system_gain(AudioHandle handle, std::int32_t gain);
    // Visit the existing registered SE names directly, without a registry copy.
    // Release names whose objects are missing or at play-status0. EOF-pending
    // status1 remains eligible. Only present values replace group1 and PCM coefficients.
    // Resolver reads variables only; it must not call AudioService methods,
    // retain the borrowed id, destroy this service, or invoke Lua. C++ exceptions
    // propagate: successful name-order prefix stays applied, current failing
    // entry and unvisited suffix stay unchanged. Both leases unwind on failure.
    std::size_t refresh_named_system_gains(const AudioSystemGainResolver& resolver);
    // Live manager settings, like output mute, are not rewound by checkpoints;
    // the captured per-instance system group is rewound with the PCM instance.
    // Live host output gate, initially false. Owner/mutation guards may throw;
    // publication allocates nothing and cannot throw. Does not stop/pause tracks,
    // alter raw controls/fades, or suppress cursor/EOF progression during mix.
    void set_output_muted(bool muted);
    bool output_muted() const;
    // Hidden stop attenuation, separate from raw group-0 gain queries.
    std::optional<std::int32_t> stop_attenuation(AudioHandle handle) const;
    // Positive int32 duration. Default completion retains the stopped object;
    // the overload explicitly selects an original project retirement policy.
    void schedule_timed_stop(AudioFades& fades, AudioHandle handle, std::uint32_t duration);
    void schedule_timed_stop(AudioFades& fades, AudioHandle handle, std::uint32_t duration,
                             AudioFadeCompletion completion);
    // Atomic owner-driven curve/PCM-control publication, with no PCM reads,
    // device output, natural EOF callbacks or name-based handle replacement.
    void advance_fades(AudioFades& fades, std::uint32_t now);
    // Owner transaction for this service's curves and associated PCM controls.
    // Keep the returned guard alive while using its borrowed AudioFades. No Lua,
    // resource IO or waits may run inside this short transaction.
    AudioFadeAccess fades();
    AudioFadeReadAccess fades() const;
    // Serial mode uses the supplied clock. A timed output owns progression
    // while attached, so owner frames never advance those same curves twice.
    void advance_fades(std::uint32_t now);
    // Includes only the track-owned hidden play ramps; owner adds fades.pending().
    std::size_t pending_play_fades() const;
    std::optional<AudioHandle> handle(std::string_view id) const;
    SoundInfo info(AudioHandle handle) const;
    bool contains(AudioHandle handle) const;
    // Missing/retired or legacy-unanchored instances return nullopt. A caller
    // resolving a live sound-relative wait must reject an unknown anchor.
    // Explicit Stop clears to engaged zero; natural EOF preserves the origin.
    std::optional<std::uint32_t> start_time(AudioHandle handle) const;
    AudioStats stats() const;
    // Owner-only, allocation-free snapshot. The serial loader must not mutate
    // this service while using it; play rechecks its current publication peak.
    AudioPreparationBudget preparation_budget() const;
    // Ordinary zero reads set EOF pending; nonempty loops fill the request.
    AudioMixResult mix(std::size_t frames);
    // Explicit exclusive sample-consumer lease. Controls/queries/completion
    // delivery remain on this service's constructor thread. The lease may mix
    // on one other thread, using this same cursor and mixer. Resource Vorbis
    // decodes from owned memory. No resource IO, Lua or device call is made.
    // Owner mix rejects while attached; close invalidates old leases without
    // rewinding playback. Service destruction retires the lease and its PCM.
    AudioOutput open_output();
    // Explicit sample-clock mode: internal curves and hidden play ramps advance
    // with actual output consumption, including silence/mute. No wall timer.
    AudioOutput open_output(std::uint32_t now);
    void close_output();
    bool output_open() const;
    // Clear pending EOF on the owner frame, retaining stopped objects until play.
    std::vector<AudioHandle> pump_completions();
    // Captures tracks, cursors, raw controls, EOF and active/stale names.
    // The live host output-mute gate is not captured or changed by restore.
    // Logical payload includes retained PCM capacity; capture histories are
    // caller-owned and are not charged to the live service PCM budget.
    AudioCheckpoint export_checkpoint(
        std::size_t maximum_payload = maximum_checkpoint_bytes) const;
    // Stages all allocations before publication; preserves the current handle
    // sequence so post-capture handles can never be issued again.
    void restore_checkpoint(const AudioCheckpoint& checkpoint,
                            std::size_t maximum_payload = maximum_checkpoint_bytes);
private:
    friend class PortableAudioAccess;
    friend class AudioOutput;
    friend class AudioFadeAccess;
    friend class AudioFadeReadAccess;
    AudioHandle play_slot(std::optional<std::string_view> id, PcmSound sound,
                          AudioPlaybackOptions options, const AudioSourceDescriptor* source = nullptr);
    void set_base_gain(bool default_manager, std::int32_t gain);
    struct Impl;
    std::shared_ptr<Impl> impl_;
    std::shared_ptr<Impl> attached_playback_;
};

class AudioFadeReadAccess {
public:
    AudioFadeReadAccess(AudioFadeReadAccess&&) noexcept = default;
    AudioFadeReadAccess& operator=(AudioFadeReadAccess&&) = delete;
    AudioFadeReadAccess(const AudioFadeReadAccess&) = delete;
    AudioFadeReadAccess& operator=(const AudioFadeReadAccess&) = delete;
    ~AudioFadeReadAccess();
    const AudioFades& operator*() const;
    const AudioFades* operator->() const;
protected:
    friend class AudioService;
    explicit AudioFadeReadAccess(std::shared_ptr<AudioService::Impl> service);
    std::shared_ptr<AudioService::Impl> service_;
    std::unique_lock<std::recursive_mutex> lock_;
};
class AudioFadeAccess : public AudioFadeReadAccess {
public:
    AudioFades& operator*() const;
    AudioFades* operator->() const;
private:
    friend class AudioService;
    explicit AudioFadeAccess(std::shared_ptr<AudioService::Impl> service);
};

// A narrow consumer token, not a thread-safe AudioService or Runtime facade.
// First successful positive mix selects its consumer thread. close/active are
// synchronized; moving/destroying this object requires its users to be joined.
// Blocks already returned to a caller are caller-owned and must be discarded
// by that embedding at pause/reset. No hidden queue or prebuffer exists here.
class AudioOutput {
public:
    AudioOutput() = default;
    ~AudioOutput();
    AudioOutput(AudioOutput&&) noexcept;
    AudioOutput& operator=(AudioOutput&&) noexcept;
    AudioOutput(const AudioOutput&) = delete;
    AudioOutput& operator=(const AudioOutput&) = delete;
    bool active() const;
    AudioMixResult mix(std::size_t frames);
    void close();
private:
    friend class AudioService;
    struct State;
    explicit AudioOutput(std::shared_ptr<State> state);
    std::shared_ptr<State> state_;
};
}
