// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "audio.hpp"
#include "audio_fades.hpp"
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace selenis {
// Original Bridge value format. Resource origins come from the successful
// encoded-resource read, never from a guessed filename or PCM contents.
enum class AudioSourceKind { resource, intrinsic };
class AudioEncodedDigest;
struct AudioResourceIdentity {
    std::string resource_key, encoded_sha1;
    std::shared_ptr<const AudioEncodedDigest> pending_sha1{};
};
struct AudioSourceDescriptor {
    AudioSourceKind kind = AudioSourceKind::intrinsic;
    std::string resource_key;
    std::string encoded_sha1;
    std::optional<AudioResourceIdentity> continuation;
    std::shared_ptr<const AudioEncodedDigest> pending_sha1{};
};
AudioSourceDescriptor resource_audio_source(std::string_view resolved_key,
                                            std::string_view encoded_bytes);
AudioSourceDescriptor intrinsic_audio_source();
void validate_audio_source(const AudioSourceDescriptor& source);
// Only Portable capture/import asks for encoded bytes to be fingerprinted.
AudioSourceDescriptor resolve_audio_source_identity(const AudioSourceDescriptor& source);
bool same_audio_source(const AudioSourceDescriptor& a, const AudioSourceDescriptor& b) noexcept;
// Canonical little-endian PCM16 bits plus rate/channels/frame count. SHA1 is
// a content consistency check, not authentication of an untrusted archive.
std::string portable_audio_pcm_sha1(const PcmSound& sound);

struct PortableAudioSource {
    std::uint64_t id = 0;
    AudioSourceDescriptor origin;
    std::uint32_t sample_rate = 0;
    std::uint16_t channels = 0;
    std::uint64_t frames = 0;
    std::string pcm_sha1;
    // Only explicitly intrinsic sources carry samples. Resource sources must
    // be read/decoded by the owning Runtime before preparation.
    std::vector<std::int16_t> intrinsic_samples;
    std::uint64_t loop_start_frame = 0;
};
struct PortableAudioPlayFade {
    std::uint32_t duration = 0, start = 0, end = 0;
    std::optional<std::uint32_t> clock;
};
struct PortableAudioTrack {
    std::uint64_t source = 0, cursor = 0;
    bool playing = true, pending_eof = false;
    AudioPlaybackOptions playback;
    std::int32_t stop_attenuation = 1000;
    std::optional<PortableAudioPlayFade> play_fade;
    // Version 3 retains the real manager and independent per-instance group 1.
    // Legacy versions infer the manager only from default_instance.
    std::optional<bool> default_manager;
    std::int32_t system_gain = 1000;
};
struct PortableAudioInstance {
    std::uint64_t id = 0;
    // A stale name/wait/curve can retain an instance after its PCM was retired.
    // This tombstone must remain distinct from any later same-name playback.
    std::optional<PortableAudioTrack> track;
};
struct PortableAudioFade {
    std::uint64_t instance = 0;
    AudioFadeParameter parameter = AudioFadeParameter::gain;
    std::int32_t from = 0, to = 0;
    std::uint32_t duration = 0, start = 0, end = 0;
    AudioFadeCompletion completion = AudioFadeCompletion::keep_playing;
    // Archive-local registration ID and actual receiver state exist only in v3.
    std::uint64_t id = 0;
    std::optional<AudioFadePhase> phase;
    std::optional<std::int32_t> current;
};
struct PortableAudioState {
    // Version 1 has no playback-origin clock. It remains readable with every
    // track explicitly unknown; it cannot carry an engaged start_time.
    static constexpr std::uint32_t current_version = 4;
    std::uint32_t version = current_version, output_sample_rate = 0;
    std::vector<PortableAudioSource> sources;
    std::vector<PortableAudioInstance> instances;
    std::map<std::string, std::uint64_t, std::less<>> names;
    std::optional<std::uint64_t> default_instance;
    std::optional<std::uint64_t> secondary_instance;
    std::vector<PortableAudioFade> fades;
    std::optional<std::uint32_t> fade_clock;
};
struct PortableAudioLimits {
    static constexpr std::size_t maximum_payload_bytes = 128 * 1024 * 1024;
    static constexpr std::size_t maximum_instances = 4096;
    std::size_t payload_bytes = maximum_payload_bytes;
};
// Process-local capture seed: source handle -> archive-local instance ID.
// Compatible with PortableScriptCaptureBindings::sounds; never serialize it.
using PortableAudioCaptureBindings = std::map<AudioHandle, std::uint64_t>;
// Process-local import results: archive-local instance ID -> destination handle.
// A script import must select only its actual wait references from this map.
using PortableAudioBindings = std::map<std::uint64_t, AudioHandle>;
// Registration identities have their own catalogue; they are not PCM handles.
using PortableAudioFadeCaptureBindings = std::map<AudioFadeId, std::uint64_t>;
using PortableAudioFadeBindings = std::map<std::uint64_t, AudioFadeId>;
struct PortableAudioDecodedResource {
    AudioSourceDescriptor origin;
    PcmSound pcm;
};
using PortableAudioResourceSources = std::map<std::uint64_t, PortableAudioDecodedResource>;

std::size_t portable_audio_payload_bytes(const PortableAudioState& state,
                                         PortableAudioLimits limits = {});
// Fails for every retained track created with the old source-less play API.
// Capture extends the optional seed only after full state validation succeeds.
PortableAudioState export_portable_audio_state(const AudioService& audio, const AudioFades& fades,
    PortableAudioCaptureBindings* captured = nullptr, PortableAudioLimits limits = {},
    PortableAudioFadeCaptureBindings* captured_fades = nullptr);
// Capture the service's own fades and PCM cursors together without holding an
// outer fade lease while computing a resource's first portable digest.
PortableAudioState export_service_audio_state(const AudioService& audio,
    PortableAudioCaptureBindings* captured = nullptr, PortableAudioLimits limits = {});

class PortableAudioImport {
public:
    PortableAudioImport();
    ~PortableAudioImport();
    PortableAudioImport(PortableAudioImport&&) noexcept;
    PortableAudioImport& operator=(PortableAudioImport&&) noexcept;
    PortableAudioImport(const PortableAudioImport&) = delete;
    PortableAudioImport& operator=(const PortableAudioImport&) = delete;
    bool ready() const noexcept;
    const PortableAudioBindings& bindings() const;
    const PortableAudioFadeBindings& fade_bindings() const;
    // Checks original destination identity and unchanged audio/fade state before
    // publishing both domains through allocation-free, nonthrowing swaps/moves.
    // The live output-mute gate remains the current host's decision.
    void publish(AudioService& audio, AudioFades& fades);
    void cancel() noexcept;
private:
    friend class PortableAudioAccess;
    struct Data;
    std::unique_ptr<Data> data_;
};
// No resource IO, decoder, device, callback or wall-clock access. The owner must
// prepare every dependent domain before publishing the destination Runtime.
PortableAudioImport prepare_portable_audio_import(AudioService& audio, AudioFades& fades,
    const PortableAudioState& state, const PortableAudioResourceSources& decoded_resources = {},
    PortableAudioLimits limits = {});
}
