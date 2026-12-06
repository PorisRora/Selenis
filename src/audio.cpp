// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/audio.hpp"
#include "selenis/audio_fades.hpp"
#include "selenis/portable_audio.hpp"
#include "audio_encoded_digest.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

namespace selenis {
namespace {
class Mutation {
public:
    explicit Mutation(bool& active) : active_(active) {
        if (active_) throw std::logic_error("audio mutation is not reentrant");
        active_ = true;
    }
    ~Mutation() { active_ = false; }
private:
    bool& active_;
};
void validate_id(std::string_view id) {
    if (id.size() > 256)
        throw std::invalid_argument("audio id requires at most 256 printable ASCII bytes");
    for (unsigned char byte : id)
        if (byte < 0x20 || byte > 0x7e)
            throw std::invalid_argument("audio id requires printable ASCII 0x20..0x7e");
}
struct Coefficients { float left, right; };
Coefficients channel_coefficients(std::int32_t gain, std::int32_t pan,
                                  std::int32_t stop_attenuation = 1000,
                                  std::int32_t base_gain = 1000,
                                  std::int32_t system_gain = 1000) noexcept {
    // Combine groups before the existing output clamp. Hidden half attenuation
    // of raw gain 2000 still produces full gain, not half of a clamped 1000.
    const auto product = static_cast<std::int64_t>(gain) * stop_attenuation;
    auto effective = std::floor(static_cast<double>(product) / 1000.0 + 0.5);
    if (base_gain != 1000 || system_gain != 1000) {
        // The evidenced manager multiplies ascending group keys: hidden -1,
        // command 0, then system 1. Clamp the bounded supported output before
        // conversion; never cast an out-of-range native float to an integer.
        float combined = static_cast<float>(base_gain);
        combined = combined * static_cast<float>(stop_attenuation) / 1000.f;
        combined = combined * static_cast<float>(gain) / 1000.f;
        combined = combined * static_cast<float>(system_gain) / 1000.f;
        effective = std::floor(static_cast<double>(std::clamp(combined, 0.f, 1000.f)) + 0.5);
    }
    const auto volume = static_cast<float>(std::clamp(effective, 0.0, 1000.0)) / 1000.0f;
    const auto theta = static_cast<float>(static_cast<double>(std::clamp(pan, -1000, 1000))
        * 3.14159265358979323846 / 4000.0);
    const auto cosine = std::cos(theta), sine = std::sin(theta);
    const auto scale = volume * 0.70710677f;
    return {scale * (cosine - sine), scale * (cosine + sine)};
}
float normalized(std::int16_t sample) {
    return static_cast<float>(sample) / (sample < 0 ? 32768.0f : 32767.0f);
}
struct PlayFade {
    std::uint32_t duration = 0, start = 0, end = 0;
    std::optional<std::uint32_t> clock;
};
struct AudioTrack {
    std::shared_ptr<const PcmSound> sound;
    std::size_t cursor = 0;
    bool playing = true;
    bool pending = false;
    AudioPlaybackOptions options;
    Coefficients coefficients;
    std::int32_t stop_attenuation = 1000;
    std::optional<PlayFade> play_fade;
    std::optional<AudioSourceDescriptor> source;
    bool default_manager = false;
    std::int32_t system_gain = 1000;
    bool active() const { return playing || pending; }
};
void charge_checkpoint(std::size_t amount, std::size_t maximum, std::size_t& charged) {
    if (amount > maximum - charged)
        throw std::length_error("audio checkpoint payload budget exceeded");
    charged += amount;
}
}

struct AudioCheckpoint::Data {
    std::shared_ptr<const unsigned char> owner;
    std::map<AudioHandle, AudioTrack> tracks;
    std::map<std::string, AudioHandle, std::less<>> names;
    std::optional<AudioHandle> default_handle;
    std::optional<AudioHandle> secondary_handle;
    std::size_t pcm_bytes = 0, payload_bytes = 0;
    AudioHandle next_handle = 1;
};

std::size_t AudioCheckpoint::payload_bytes() const noexcept {
    return data_ ? data_->payload_bytes : 0;
}

struct AudioService::Impl {
    using Track = AudioTrack;
    AudioLimits limits;
    const std::thread::id owner = std::this_thread::get_id();
    mutable std::recursive_mutex access;
    bool alive = true, output_attached = false;
    std::uint64_t output_generation = 0;
    std::optional<std::thread::id> output_consumer;
    const std::shared_ptr<const unsigned char> checkpoint_owner =
        std::make_shared<const unsigned char>(0);
    std::map<AudioHandle, Track> tracks;
    std::map<std::string, AudioHandle, std::less<>> names;
    std::optional<AudioHandle> default_handle;
    std::optional<AudioHandle> secondary_handle;
    std::size_t pcm_bytes = 0;
    std::size_t decoder_read_failures = 0;
    AudioHandle next_handle = 1;
    bool mutating = false;
    bool resolving_system_gains = false;
    bool output_muted = false;
    AudioFades fades;
    struct SampleClock { std::uint32_t origin; std::uint64_t frames = 0; };
    std::optional<SampleClock> sample_clock;
    std::optional<std::uint32_t> last_sample_time;
    std::int32_t default_base_gain = 1000, named_base_gain = 1000;

    Coefficients channels_for(const Track& track) const noexcept {
        return channel_coefficients(track.options.gain, track.options.pan,
                                    track.stop_attenuation,
                                    track.default_manager ? default_base_gain : named_base_gain,
                                    track.system_gain);
    }

    explicit Impl(AudioLimits supplied) : limits(std::move(supplied)) {
        if (!limits.output_sample_rate)
            throw std::invalid_argument("audio output sample rate must be nonzero");
        if (!limits.maximum_preparation_bytes)
            throw std::invalid_argument("audio preparation budget must be positive");
        if (limits.maximum_play_fades > 4096)
            throw std::invalid_argument("audio play fade budget exceeds project maximum 4096");
        if (limits.maximum_tracks > static_cast<std::uint64_t>(
                std::numeric_limits<std::int64_t>::max()) / 32768)
            throw std::invalid_argument("audio track budget exceeds supported accumulation count");
        if (limits.maximum_mix_frames > std::vector<float>().max_size() / 2
            || limits.maximum_mix_frames > std::vector<std::int16_t>().max_size() / 2)
            throw std::invalid_argument("audio mix budget exceeds stereo buffer extent");
    }
    std::unique_lock<std::recursive_mutex> owner_lock() const {
        if (std::this_thread::get_id() != owner)
            throw std::logic_error("audio service requires its constructor thread");
        std::unique_lock<std::recursive_mutex> lock(access);
        if (resolving_system_gains)
            throw std::logic_error("system gain resolver must not call audio service methods");
        return lock;
    }
    void detach_output() noexcept { output_attached = false; output_consumer.reset(); }
    AudioMixResult mix(std::size_t frames);
    AudioMixResult mix_tracks(std::map<AudioHandle, Track>& selected, std::size_t frames);
    AudioMixResult mix_timed(std::size_t frames);
    void advance_curves(std::map<AudioHandle, Track>& selected, AudioFades& curves,
                        std::size_t& selected_bytes, std::uint32_t now);
    std::uint32_t sample_time(std::uint64_t frames) const {
        const auto rate = limits.output_sample_rate;
        const auto whole = frames / rate;
        if (whole > UINT32_MAX / 1000) throw std::overflow_error("audio sample clock exhausted");
        const auto ms = whole * 1000 + frames % rate * 1000 / rate;
        if (ms > UINT32_MAX - sample_clock->origin) throw std::overflow_error("audio sample clock exhausted");
        return sample_clock->origin + static_cast<std::uint32_t>(ms);
    }
    void publish_output_muted(bool muted) noexcept { output_muted = muted; }
    static std::size_t bytes(const PcmSound& sound) {
        // A moved vector may have spare storage: charge it instead of hiding it.
        if (sound.samples.capacity() > std::numeric_limits<std::size_t>::max() / sizeof(std::int16_t))
            throw std::length_error("audio PCM storage extent overflow");
        return sound.storage().total();
    }
    struct CheckpointCharge { std::size_t pcm = 0, payload = 0; };
    CheckpointCharge check_checkpoint(const std::map<AudioHandle, Track>& supplied_tracks,
        const std::map<std::string, AudioHandle, std::less<>>& supplied_names,
        std::optional<AudioHandle> supplied_default, std::optional<AudioHandle> supplied_secondary,
        AudioHandle supplied_next, std::size_t maximum_payload) const {
        if (supplied_tracks.size() > limits.maximum_tracks
            || supplied_names.size() > limits.maximum_names)
            throw std::length_error("audio checkpoint track/name budget exceeded");
        CheckpointCharge charge;
        std::size_t play_fades = 0;
        for (const auto& entry : supplied_tracks) {
            const auto& track = entry.second;
            if (!entry.first || (supplied_next && entry.first >= supplied_next) || !track.sound)
                throw std::invalid_argument("audio checkpoint has an invalid track handle");
            const auto& sound = *track.sound;
            if ((sound.channels != 1 && sound.channels != 2)
                || sound.sample_rate != limits.output_sample_rate
                || sound.samples.size() % sound.channels != 0 || track.cursor > sound.frames()
                || (sound.loop_start_frame && sound.loop_start_frame >= sound.frames())
                || (track.source && track.source->continuation && !sound.loop_start_frame)
                || (track.options.loop && !sound.frames())
                || track.stop_attenuation < 0 || track.stop_attenuation > 1000
                || (track.pending && (track.playing || track.options.loop || track.cursor != sound.frames())))
                throw std::invalid_argument("audio checkpoint has an invalid PCM playback state");
            if (track.play_fade) {
                const auto& fade = *track.play_fade;
                if (!fade.duration || fade.duration > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())
                    || (fade.clock && (*fade.clock < fade.start || *fade.clock >= fade.end))
                    || (fade.clock && (fade.duration > std::numeric_limits<std::uint32_t>::max() - fade.start
                                      || fade.end != fade.start + fade.duration))
                    || (!fade.clock && (fade.start || fade.end)))
                    throw std::invalid_argument("audio checkpoint has an invalid play fade state");
                if (++play_fades > limits.maximum_play_fades)
                    throw std::length_error("audio checkpoint play fade budget exceeded");
            }
            const auto pcm = bytes(sound);
            if (pcm > limits.maximum_pcm_bytes - charge.pcm)
                throw std::length_error("audio checkpoint PCM budget exceeded");
            if (charge.pcm > limits.maximum_preparation_bytes
                || pcm > limits.maximum_preparation_bytes - charge.pcm)
                throw std::length_error("audio checkpoint resident preparation budget exceeded");
            charge.pcm += pcm;
            charge_checkpoint(sizeof(AudioHandle) + sizeof(Track) + sizeof(PcmSound),
                              maximum_payload, charge.payload);
            charge_checkpoint(pcm, maximum_payload, charge.payload);
            if (track.source) {
                validate_audio_source(*track.source);
                const auto identity_bytes = track.source->pending_sha1 ? 40 : track.source->encoded_sha1.size();
                charge_checkpoint(8 + track.source->resource_key.size() + identity_bytes,
                                  maximum_payload, charge.payload);
                if (track.source->continuation) charge_checkpoint(8
                    + track.source->continuation->resource_key.size()
                    + (track.source->continuation->pending_sha1 ? 40 : track.source->continuation->encoded_sha1.size()),
                    maximum_payload, charge.payload);
            }
        }
        for (const auto& entry : supplied_names) {
            validate_id(entry.first);
            if (!entry.second || (supplied_next && entry.second >= supplied_next))
                throw std::invalid_argument("audio checkpoint has an invalid registered handle");
            charge_checkpoint(sizeof(std::pair<const std::string, AudioHandle>),
                              maximum_payload, charge.payload);
            charge_checkpoint(entry.first.size() + 1, maximum_payload, charge.payload);
        }
        if (supplied_default) {
            if (!*supplied_default || (supplied_next && *supplied_default >= supplied_next))
                throw std::invalid_argument("audio checkpoint has an invalid default handle");
            charge_checkpoint(sizeof(AudioHandle), maximum_payload, charge.payload);
        }
        if (supplied_secondary) {
            if (!*supplied_secondary || (supplied_next && *supplied_secondary >= supplied_next)
                || supplied_secondary == supplied_default)
                throw std::invalid_argument("audio checkpoint has an invalid secondary handle");
            charge_checkpoint(sizeof(AudioHandle), maximum_payload, charge.payload);
        }
        return charge;
    }
    void retire(AudioHandle handle) {
        const auto found = tracks.find(handle);
        if (found == tracks.end()) return;
        pcm_bytes -= bytes(*found->second.sound);
        tracks.erase(found);
    }
};

AudioService::AudioService(AudioLimits limits) : impl_(std::make_shared<Impl>(std::move(limits))) {}
void AudioService::prepare_handle_adoption(const AudioService& live) {
    const auto lock = impl_->owner_lock();
    const auto live_lock = live.impl_->owner_lock();
    if(!impl_->tracks.empty() || !impl_->names.empty() || impl_->default_handle || impl_->secondary_handle)
        throw std::logic_error("audio handle adoption requires an empty candidate");
    if(!live.impl_->next_handle || !impl_->next_handle)impl_->next_handle=0;
    else impl_->next_handle=std::max(impl_->next_handle,live.impl_->next_handle);
}
void AudioService::copy_playback_from(const AudioService& live) {
    const auto lock = impl_->owner_lock();
    const auto live_lock = live.impl_->owner_lock();
    if (!impl_->tracks.empty() || impl_->output_attached)
        throw std::logic_error("audio playback staging requires an empty private service");
    impl_->tracks = live.impl_->tracks;
    impl_->names = live.impl_->names;
    impl_->default_handle = live.impl_->default_handle;
    impl_->secondary_handle = live.impl_->secondary_handle;
    impl_->pcm_bytes = live.impl_->pcm_bytes;
    impl_->next_handle = live.impl_->next_handle;
    impl_->fades = live.impl_->fades;
    impl_->default_base_gain = live.impl_->default_base_gain;
    impl_->named_base_gain = live.impl_->named_base_gain;
    impl_->output_muted = live.impl_->output_muted;
}
void AudioService::publish_playback_from(AudioService& candidate) {
    const auto lock = impl_->owner_lock();
    const auto candidate_lock = candidate.impl_->owner_lock();
    if (candidate.impl_->output_attached || candidate.impl_->limits.output_sample_rate != impl_->limits.output_sample_rate)
        throw std::logic_error("audio playback candidate has a different output contract");
    static_assert(std::is_nothrow_move_assignable_v<AudioFades>);
    impl_->tracks.swap(candidate.impl_->tracks);
    impl_->names.swap(candidate.impl_->names);
    std::swap(impl_->default_handle, candidate.impl_->default_handle);
    std::swap(impl_->secondary_handle, candidate.impl_->secondary_handle);
    std::swap(impl_->pcm_bytes, candidate.impl_->pcm_bytes);
    // IDs allocated by a discarded candidate may already have escaped.
    const auto next = (!impl_->next_handle || !candidate.impl_->next_handle) ? 0
        : std::max(impl_->next_handle, candidate.impl_->next_handle);
    impl_->next_handle = candidate.impl_->next_handle = next;
    std::swap(impl_->fades, candidate.impl_->fades);
    std::swap(impl_->default_base_gain, candidate.impl_->default_base_gain);
    std::swap(impl_->named_base_gain, candidate.impl_->named_base_gain);
    std::swap(impl_->output_muted, candidate.impl_->output_muted);
}
void AudioService::stage_playback(AudioService& candidate) noexcept {
    if (attached_playback_ || candidate.attached_playback_) std::terminate();
    attached_playback_ = std::move(impl_);
    impl_ = candidate.impl_;
}
void AudioService::unstage_playback() noexcept {
    if (!attached_playback_) std::terminate();
    impl_.swap(attached_playback_);
    attached_playback_.reset();
}
AudioService::~AudioService() {
    // A retained output token may outlive its service, but cannot keep playing
    // that retired instance or retain its PCM through the service's track map.
    std::lock_guard<std::recursive_mutex> lock(impl_->access);
    impl_->alive = false;
    impl_->detach_output();
    impl_->tracks.clear();
    impl_->names.clear();
    impl_->pcm_bytes = 0;
}

AudioHandle AudioService::play(std::string_view id, PcmSound sound, AudioPlaybackOptions options) {
    return play_slot(id, std::move(sound), options);
}
AudioHandle AudioService::play_default(PcmSound sound, AudioPlaybackOptions options) {
    return play_slot({}, std::move(sound), options);
}
AudioHandle AudioService::play(std::string_view id, PcmSound sound, AudioPlaybackOptions options,
                               const AudioSourceDescriptor& source) {
    return play_slot(id, std::move(sound), options, &source);
}
AudioHandle AudioService::play_default(PcmSound sound, AudioPlaybackOptions options,
                                       const AudioSourceDescriptor& source) {
    return play_slot({}, std::move(sound), options, &source);
}
AudioHandle AudioService::play_slot(std::optional<std::string_view> id, PcmSound sound,
                                  AudioPlaybackOptions options, const AudioSourceDescriptor* source) {
    const auto lock = impl_->owner_lock();
    Mutation mutation(impl_->mutating);
    if (id) validate_id(*id);
    if (source) validate_audio_source(*source);
    if ((sound.channels != 1 && sound.channels != 2)
        || !sound.sample_rate || sound.sample_rate != impl_->limits.output_sample_rate
        || sound.samples.size() % sound.channels != 0
        || (sound.loop_start_frame && sound.loop_start_frame >= sound.frames())
        || (source && source->continuation && !sound.loop_start_frame))
        throw std::invalid_argument("audio requires whole PCM16 mono/stereo frames at the output rate");
    if (!sound.valid_window() || (sound.windowed && source && source->kind!=AudioSourceKind::resource))
        throw std::invalid_argument("windowed playback metadata or source identity does not match the reader");
    if (options.loop && !sound.frames())
        throw std::invalid_argument("looping audio requires nonempty PCM");
    if (options.fade_in_ms > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()))
        throw std::invalid_argument("audio play fade requires a nonnegative int32 duration");
    const auto attenuation = options.fade_in_ms ? 0 : 1000;
    const auto coefficients = channel_coefficients(options.gain, options.pan, attenuation,
                                                   id ? impl_->named_base_gain : impl_->default_base_gain);
    if (!impl_->next_handle) throw std::overflow_error("audio handle sequence exhausted");
    auto bytes = Impl::bytes(sound);
    // Old/stopped owners still exist until successful publication. Do not use
    // the smaller final retained set to hide the replacement's real PCM peak.
    if (bytes > impl_->limits.maximum_preparation_bytes
        || impl_->pcm_bytes > impl_->limits.maximum_preparation_bytes - bytes)
        throw std::length_error("audio replacement preparation budget exceeded");
    const auto named = id ? impl_->names.find(*id) : impl_->names.end();
    const auto previous = id ? (named == impl_->names.end() ? AudioHandle{0} : named->second)
                             : impl_->default_handle.value_or(0);
    if (id && named == impl_->names.end() && impl_->names.size() >= impl_->limits.maximum_names)
        throw std::length_error("audio name budget exceeded");

    // Replacement explicitly stops the old handle. Other pending tracks remain
    // live; only stopped tracks are omitted from the staged manager snapshot.
    std::size_t retained_tracks = 0, retained_bytes = 0, retained_play_fades = 0;
    for (const auto& entry : impl_->tracks) {
        if (!entry.second.active() || entry.first == previous) continue;
        ++retained_tracks;
        retained_bytes += Impl::bytes(*entry.second.sound);
        if (entry.second.play_fade) ++retained_play_fades;
    }
    if (retained_tracks >= impl_->limits.maximum_tracks)
        throw std::length_error("audio track budget exceeded");
    if (options.fade_in_ms && retained_play_fades >= impl_->limits.maximum_play_fades)
        throw std::length_error("audio play fade budget exceeded");
    const auto available = impl_->limits.maximum_pcm_bytes - retained_bytes;
    std::optional<AudioSourceDescriptor> compact_source;
    if (bytes > available) {
        // Flat PCM can outlive a mutable resource without keeping its encoded
        // input once its original identity is known. Charge the full peak above.
        if (!sound.encoded_source || sound.windowed || !source || !source->pending_sha1
            || source->continuation || source->pending_sha1->owned_bytes() != sound.encoded_source
            || sound.storage().pcm > available)
            throw std::length_error("audio PCM budget exceeded");
        compact_source = resolve_audio_source_identity(*source);
        source = &*compact_source;
        sound.encoded_source.reset();
        bytes = Impl::bytes(sound);
    }

    std::map<AudioHandle, Impl::Track> staged_tracks;
    for (const auto& entry : impl_->tracks)
        if (entry.second.active() && entry.first != previous)
            staged_tracks.emplace(entry);
    auto staged_names = impl_->names;
    const auto next = impl_->next_handle;
    auto owned = std::make_shared<const PcmSound>(std::move(sound));
    const auto play_fade = options.fade_in_ms
        ? std::optional<PlayFade>{PlayFade{options.fade_in_ms, 0, 0, {}}} : std::nullopt;
    staged_tracks.emplace(next, Impl::Track{std::move(owned), 0, true, false, options, coefficients,
                                          attenuation, play_fade,
                                          source ? std::optional<AudioSourceDescriptor>{*source} : std::nullopt,
                                          !id, 1000});
    if (id) {
        auto staged_name = staged_names.find(*id);
        if (staged_name == staged_names.end()) staged_names.emplace(std::string(*id), next);
        else staged_name->second = next;
    }

    impl_->tracks.swap(staged_tracks);
    impl_->names.swap(staged_names);
    impl_->pcm_bytes = retained_bytes + bytes;
    impl_->next_handle = next == std::numeric_limits<AudioHandle>::max() ? 0 : next + 1;
    if (!id) impl_->default_handle = next;
    return next;
}

void AudioService::stop(AudioHandle handle) {
    const auto lock = impl_->owner_lock();
    Mutation mutation(impl_->mutating);
    const auto found = impl_->tracks.find(handle);
    if (found != impl_->tracks.end()) {
        found->second.playing = false;
        found->second.pending = false;
        found->second.options.start_time = 0;
    }
}

void AudioService::stop_named(std::string_view id) {
    const auto lock = impl_->owner_lock();
    Mutation mutation(impl_->mutating);
    const auto named = impl_->names.find(id);
    if (named == impl_->names.end()) return;
    const auto found = impl_->tracks.find(named->second);
    if (found != impl_->tracks.end()) {
        found->second.playing = false;
        found->second.pending = false;
        found->second.options.start_time = 0;
    }
}

void AudioService::retire(AudioHandle handle) {
    const auto lock = impl_->owner_lock();
    Mutation mutation(impl_->mutating);
    impl_->retire(handle);
}

void AudioService::retire_named(std::string_view id) {
    const auto lock = impl_->owner_lock();
    Mutation mutation(impl_->mutating);
    const auto found = impl_->names.find(id);
    if (found != impl_->names.end()) impl_->retire(found->second);
}

void AudioService::reset_playback() {
    const auto lock = impl_->owner_lock();
    Mutation mutation(impl_->mutating);
    impl_->tracks.clear();
    impl_->names.clear();
    impl_->default_handle.reset();
    impl_->secondary_handle.reset();
    impl_->fades.clear();
    impl_->pcm_bytes = 0;
}

void AudioService::set_gain(AudioHandle handle, std::int32_t gain) {
    const auto lock = impl_->owner_lock();
    Mutation mutation(impl_->mutating);
    const auto found = impl_->tracks.find(handle);
    if (found == impl_->tracks.end()) return;
    found->second.options.gain = gain;
    found->second.coefficients = impl_->channels_for(found->second);
}

void AudioService::set_pan(AudioHandle handle, std::int32_t pan) {
    const auto lock = impl_->owner_lock();
    Mutation mutation(impl_->mutating);
    const auto found = impl_->tracks.find(handle);
    if (found == impl_->tracks.end()) return;
    found->second.options.pan = pan;
    found->second.coefficients = impl_->channels_for(found->second);
}

void AudioService::set_default_base_gain(std::int32_t gain) { set_base_gain(true, gain); }
void AudioService::set_named_base_gain(std::int32_t gain) { set_base_gain(false, gain); }
void AudioService::set_base_gain(bool default_manager, std::int32_t gain) {
    const auto lock = impl_->owner_lock();
    Mutation mutation(impl_->mutating);
    (default_manager ? impl_->default_base_gain : impl_->named_base_gain) = gain;
    for (auto& entry : impl_->tracks)
        if (entry.second.default_manager == default_manager)
            entry.second.coefficients = impl_->channels_for(entry.second);
}
void AudioService::set_system_gain(AudioHandle handle, std::int32_t gain) {
    const auto lock = impl_->owner_lock();
    Mutation mutation(impl_->mutating);
    const auto found = impl_->tracks.find(handle);
    if (found == impl_->tracks.end()) return;
    found->second.system_gain = gain;
    found->second.coefficients = impl_->channels_for(found->second);
}

std::size_t AudioService::refresh_named_system_gains(const AudioSystemGainResolver& resolver) {
    const auto lock = impl_->owner_lock();
    if (!resolver) throw std::invalid_argument("system gain refresh requires a variable resolver");
    Mutation mutation(impl_->mutating);
    Mutation callback_lease(impl_->resolving_system_gains);
    std::size_t updated = 0;
    for (auto name = impl_->names.begin(); name != impl_->names.end();) {
        const auto current = name++;
        const auto found = impl_->tracks.find(current->second);
        // active() is the existing public playing-status consumer, including
        // a real zero-read EOF that has not reached the owner completion pump.
        if (found == impl_->tracks.end() || !found->second.active()) {
            impl_->names.erase(current);
            continue;
        }
        const auto value = resolver(current->first);
        if (!value) continue;
        auto& track = found->second;
        track.system_gain = *value;
        track.coefficients = impl_->channels_for(track);
        ++updated;
    }
    return updated;
}

void AudioService::set_output_muted(bool muted) {
    const auto lock = impl_->owner_lock();
    Mutation mutation(impl_->mutating);
    impl_->publish_output_muted(muted);
}
bool AudioService::output_muted() const {
    const auto lock = impl_->owner_lock();
    return impl_->output_muted;
}

std::optional<std::int32_t> AudioService::stop_attenuation(AudioHandle handle) const {
    const auto lock = impl_->owner_lock();
    const auto found = impl_->tracks.find(handle);
    if (found == impl_->tracks.end()) return {};
    return found->second.stop_attenuation;
}

void AudioService::schedule_timed_stop(AudioFades& fades, AudioHandle handle,
                                      std::uint32_t duration) {
    schedule_timed_stop(fades, handle, duration, AudioFadeCompletion::stop);
}

void AudioService::schedule_timed_stop(AudioFades& fades, AudioHandle handle,
                                      std::uint32_t duration, AudioFadeCompletion completion) {
    const auto lock = impl_->owner_lock();
    Mutation mutation(impl_->mutating);
    if (!duration || duration > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())
        || (completion != AudioFadeCompletion::stop && completion != AudioFadeCompletion::retire))
        throw std::invalid_argument("timed stop requires positive int32 duration and stop/retire completion");
    const auto found = impl_->tracks.find(handle);
    if (found == impl_->tracks.end()) return;
    fades.schedule(handle, AudioFadeParameter::stop_gain, found->second.stop_attenuation,
                   0, duration, completion);
    // Play and timed Stop share native hidden group -1. Only successful
    // scheduling replaces the play ramp; gain/pan remain independent.
    found->second.play_fade.reset();
}

void AudioService::Impl::advance_curves(std::map<AudioHandle, Track>& staged_tracks,
                                       AudioFades& staged_fades, std::size_t& staged_pcm_bytes,
                                       std::uint32_t now) {
    const auto samples = staged_fades.advance(now);
    for (auto& entry : staged_tracks) {
        auto& track = entry.second;
        if (!track.play_fade) continue;
        auto& fade = *track.play_fade;
        if (fade.clock && now < *fade.clock)
            throw std::invalid_argument("audio play fade clock decreased");
        if (!fade.start) {
            if (fade.duration > std::numeric_limits<std::uint32_t>::max() - now)
                throw std::overflow_error("audio play fade deadline wraps the supported clock");
            fade.start = now;
            fade.end = now + fade.duration;
        }
        if (now > fade.start && now >= fade.end) {
            track.stop_attenuation = 1000;
            track.play_fade.reset();
        } else {
            const auto value = std::fma(1000.0 / fade.duration, static_cast<double>(now - fade.start), 0.0);
            track.stop_attenuation = static_cast<std::int32_t>(value);
            fade.clock = now;
        }
    }
    for (const auto& sample : samples) {
        const auto found = staged_tracks.find(sample.handle);
        if (found == staged_tracks.end()) {
            staged_fades.cancel(sample.handle);
            continue;
        }
        auto& track = found->second;
        switch (sample.parameter) {
        case AudioFadeParameter::gain: track.options.gain = sample.value; break;
        case AudioFadeParameter::pan: track.options.pan = sample.value; break;
        case AudioFadeParameter::stop_gain:
            track.play_fade.reset();
            track.stop_attenuation = sample.value;
            if (sample.finished) {
                if (sample.completion == AudioFadeCompletion::retire) {
                    staged_pcm_bytes -= bytes(*track.sound);
                    staged_tracks.erase(found);
                    staged_fades.cancel(sample.handle);
                    continue;
                }
                track.playing = false;
                track.pending = false;
                track.options.start_time = 0;
            }
            break;
        }
    }
    for (auto& entry : staged_tracks) {
        auto& track = entry.second;
        track.coefficients = channels_for(track);
    }
}

void AudioService::advance_fades(AudioFades& fades, std::uint32_t now) {
    const auto lock = impl_->owner_lock();
    if (&fades == &impl_->fades && impl_->output_attached && impl_->sample_clock) return;
    Mutation mutation(impl_->mutating);
    if (!fades.pending() && std::none_of(impl_->tracks.begin(), impl_->tracks.end(),
                                       [](const auto& entry) { return entry.second.play_fade.has_value(); })) return;
    auto staged_fades = fades;
    auto staged_tracks = impl_->tracks;
    auto staged_pcm_bytes = impl_->pcm_bytes;
    impl_->advance_curves(staged_tracks, staged_fades, staged_pcm_bytes, now);
    // All allocation and validation precede the no-throw publication.
    impl_->tracks.swap(staged_tracks);
    impl_->pcm_bytes = staged_pcm_bytes;
    fades = std::move(staged_fades);
}

AudioFadeReadAccess::AudioFadeReadAccess(std::shared_ptr<AudioService::Impl> service)
    : service_(std::move(service)), lock_(service_->owner_lock()) {}
AudioFadeReadAccess::~AudioFadeReadAccess() = default;
const AudioFades& AudioFadeReadAccess::operator*() const { return service_->fades; }
const AudioFades* AudioFadeReadAccess::operator->() const { return &service_->fades; }
AudioFadeAccess::AudioFadeAccess(std::shared_ptr<AudioService::Impl> service)
    : AudioFadeReadAccess(std::move(service)) {
    if (service_->mutating) throw std::logic_error("audio fade edit during mutation is unsupported");
}
AudioFades& AudioFadeAccess::operator*() const { return service_->fades; }
AudioFades* AudioFadeAccess::operator->() const { return &service_->fades; }
AudioFadeAccess AudioService::fades() { return AudioFadeAccess(impl_); }
AudioFadeReadAccess AudioService::fades() const { return AudioFadeReadAccess(impl_); }
void AudioService::advance_fades(std::uint32_t now) {
    const auto lock = impl_->owner_lock();
    if (impl_->output_attached && impl_->sample_clock) return;
    if (impl_->last_sample_time) now = std::max(now, *impl_->last_sample_time);
    advance_fades(impl_->fades, now);
}

std::size_t AudioService::pending_play_fades() const {
    const auto lock = impl_->owner_lock();
    return static_cast<std::size_t>(std::count_if(impl_->tracks.begin(), impl_->tracks.end(),
        [](const auto& entry) { return entry.second.play_fade.has_value(); }));
}

std::optional<AudioHandle> AudioService::handle(std::string_view id) const {
    const auto lock = impl_->owner_lock();
    const auto found = impl_->names.find(id);
    if (found == impl_->names.end()) return {};
    return found->second;
}
std::optional<AudioHandle> AudioService::default_handle() const {
    const auto lock = impl_->owner_lock();
    return impl_->default_handle;
}
std::optional<AudioHandle> AudioService::secondary_handle() const {
    const auto lock = impl_->owner_lock();
    return impl_->secondary_handle;
}

void AudioService::clear_default_handle() {
    const auto lock = impl_->owner_lock();
    Mutation mutation(impl_->mutating);
    impl_->default_handle.reset();
}

std::optional<AudioHandle> AudioService::begin_default_crossfade() {
    const auto lock = impl_->owner_lock();
    Mutation mutation(impl_->mutating);
    if (impl_->secondary_handle) impl_->retire(*impl_->secondary_handle);
    impl_->secondary_handle = impl_->default_handle;
    impl_->default_handle.reset();
    return impl_->secondary_handle;
}

void AudioService::retire_default_secondary() {
    const auto lock = impl_->owner_lock();
    Mutation mutation(impl_->mutating);
    if (impl_->secondary_handle) impl_->retire(*impl_->secondary_handle);
    impl_->secondary_handle.reset();
}

SoundInfo AudioService::info(AudioHandle handle) const {
    const auto lock = impl_->owner_lock();
    const auto found = impl_->tracks.find(handle);
    if (found == impl_->tracks.end()) return {};
    return {found->second.active() ? (found->second.options.loop ? 2 : 1) : 0,
            found->second.options.gain, found->second.options.pan};
}

AudioStats AudioService::stats() const {
    const auto lock = impl_->owner_lock();
    AudioStats stats{impl_->tracks.size(),impl_->names.size(),impl_->pcm_bytes};
    for (const auto& entry:impl_->tracks) {
        const auto usage=entry.second.sound->storage();
        stats.encoded_bytes+=usage.encoded;stats.decoder_bytes+=usage.decoder;
    }
    stats.pcm_bytes-=stats.encoded_bytes+stats.decoder_bytes;
    stats.decoder_read_failures=impl_->decoder_read_failures;
    return stats;
}
AudioPreparationBudget AudioService::preparation_budget() const {
    const auto lock = impl_->owner_lock();
    return {impl_->pcm_bytes, impl_->limits.maximum_preparation_bytes};
}
bool AudioService::contains(AudioHandle handle) const {
    const auto lock = impl_->owner_lock();
    return impl_->tracks.find(handle) != impl_->tracks.end();
}

std::optional<std::uint32_t> AudioService::start_time(AudioHandle handle) const {
    const auto lock = impl_->owner_lock();
    const auto found = impl_->tracks.find(handle);
    if (found == impl_->tracks.end()) return {};
    return found->second.options.start_time;
}

AudioMixResult AudioService::Impl::mix_tracks(std::map<AudioHandle, Track>& selected, std::size_t frames) {
    if (frames > limits.maximum_mix_frames)
        throw std::length_error("audio mix frame budget exceeded");
    if (!frames) return {};
    std::vector<float> accumulator(frames * 2, 0);
    AudioMixResult result;
    result.stereo.resize(frames * 2, 0);
    for (const auto& entry : selected) {
        const auto& track = entry.second;
        if (!track.playing) continue;
        const auto count = track.options.loop ? frames : std::min(frames, track.sound->frames() - track.cursor);
        if (count > std::numeric_limits<std::size_t>::max() - result.source_frames_consumed)
            throw std::length_error("audio consumed frame counter overflow");
        result.source_frames_consumed += count;
    }
    // All possible allocations and counter failures precede cursor changes.
    for (auto& entry : selected) {
        auto& track = entry.second;
        if (!track.playing) continue;
        const auto& sound = *track.sound;
        std::size_t output_frame = 0;
        do {
            // Rewind only when another frame is actually requested. A read
            // ending exactly at the boundary retains that cursor until then.
            if (track.options.loop && track.cursor == sound.frames()) track.cursor = sound.loop_start_frame;
            auto count = std::min(frames - output_frame, sound.frames() - track.cursor);
            if (!count) {
                track.playing = false;
                track.pending = true;
                break;
            }
            std::array<std::int16_t,1024> window;
            const std::int16_t* input;
            if (sound.windowed) {
                count=std::min(count,window.size()/sound.channels);
                try { sound.windowed->read(track.cursor,count,window.data()); }
                catch (const std::invalid_argument&) {
                    // A damaged packet is a source failure, not an exception
                    // out of the device callback. Never rewind/retry a failed loop.
                    const auto left=frames-output_frame;
                    result.source_frames_consumed-=track.options.loop ? left : std::min(left,sound.frames()-track.cursor);
                    track.playing=false;track.pending=!track.options.loop;track.cursor=sound.frames();
                    ++decoder_read_failures;break;
                }
                input=window.data();
            } else input=sound.samples.data()+track.cursor*sound.channels;
            for (std::size_t frame = 0; frame < count; ++frame) {
                const auto source = frame * sound.channels;
                const auto output = (output_frame + frame) * 2;
                accumulator[output] += normalized(input[source]) * track.coefficients.left;
                accumulator[output + 1] += normalized(input[source + (sound.channels == 2 ? 1 : 0)])
                    * track.coefficients.right;
            }
            track.cursor += count;
            output_frame += count;
        } while (output_frame < frames && (track.options.loop || track.cursor < sound.frames()));
    }
    // Both default and named tracks have already consumed PCM and updated EOF.
    // Only the final output is silenced; the initialized stereo zeros are exact.
    if (!output_muted) {
        for (std::size_t sample = 0; sample < accumulator.size(); ++sample) {
            const auto clipped = std::clamp(accumulator[sample], -1.0f, 1.0f);
            result.stereo[sample] = static_cast<std::int16_t>(std::round(
                clipped * (clipped < 0 ? 32768.0f : 32767.0f)));
        }
    }
    return result;
}

AudioMixResult AudioService::Impl::mix(std::size_t frames) {
    Mutation mutation(mutating);
    return mix_tracks(tracks, frames);
}
AudioMixResult AudioService::Impl::mix_timed(std::size_t frames) {
    Mutation mutation(mutating);
    if (frames > limits.maximum_mix_frames) throw std::length_error("audio mix frame budget exceeded");
    if (!frames) return {};
    if (frames > UINT64_MAX - sample_clock->frames) throw std::overflow_error("audio sample clock exhausted");
    const auto end_frames = sample_clock->frames + frames;
    const auto end_time = sample_time(end_frames);
    if (!fades.pending() && std::none_of(tracks.begin(), tracks.end(),
                                       [](const auto& item) { return item.second.play_fade.has_value(); })) {
        auto result = mix_tracks(tracks, frames);
        sample_clock->frames = end_frames; last_sample_time = end_time;
        return result;
    }
    auto staged = tracks;
    auto curves = fades;
    auto bytes = pcm_bytes;
    AudioMixResult result;
    result.stereo.reserve(frames * 2);
    std::size_t done = 0;
    // Integer-millisecond curves are evaluated at each actual sample interval.
    // Every allocation/overflow stays on private state until the whole request
    // can publish; a failed block consumes neither PCM nor curve time.
    while (done < frames) {
        const auto position = sample_clock->frames + done;
        const auto now = sample_time(position);
        const auto rate = limits.output_sample_rate;
        const auto fraction = position % rate;
        const auto next_ms = fraction * 1000 / rate + 1;
        const auto boundary = (next_ms * rate + 999) / 1000;
        const auto count = std::min<std::size_t>(frames - done, std::max<std::uint64_t>(1, boundary - fraction));
        advance_curves(staged, curves, bytes, now);
        auto block = mix_tracks(staged, count);
        if (block.source_frames_consumed > SIZE_MAX - result.source_frames_consumed)
            throw std::length_error("audio consumed frame counter overflow");
        result.source_frames_consumed += block.source_frames_consumed;
        result.stereo.insert(result.stereo.end(), block.stereo.begin(), block.stereo.end());
        done += count;
    }
    // Splitting for coefficient evaluation does not invent an additional public
    // zero-read/EOF event inside an originally nonempty finite read.
    for (auto& item : staged) {
        auto& after = item.second;
        const auto before = tracks.find(item.first);
        if (after.pending && before != tracks.end() && before->second.playing
            && before->second.cursor < before->second.sound->frames()) {
            after.pending = false; after.playing = true;
        }
    }
    tracks.swap(staged); fades = std::move(curves); pcm_bytes = bytes;
    sample_clock->frames = end_frames; last_sample_time = end_time;
    return result;
}

AudioMixResult AudioService::mix(std::size_t frames) {
    const auto lock = impl_->owner_lock();
    if (impl_->output_attached)
        throw std::logic_error("serial mixing is unavailable while an audio output is attached");
    return impl_->mix(frames);
}

struct AudioOutput::State {
    std::shared_ptr<AudioService::Impl> service;
    std::uint64_t generation;
};

AudioOutput AudioService::open_output() {
    const auto lock = impl_->owner_lock();
    Mutation mutation(impl_->mutating);
    if (impl_->output_attached)
        throw std::logic_error("an audio output is already attached");
    if (impl_->output_generation == std::numeric_limits<std::uint64_t>::max())
        throw std::overflow_error("audio output generation exhausted");
    auto state = std::make_shared<AudioOutput::State>();
    state->service = impl_;
    state->generation = impl_->output_generation + 1;
    impl_->output_generation = state->generation;
    impl_->output_consumer.reset();
    impl_->output_attached = true;
    impl_->sample_clock.reset();
    return AudioOutput(std::move(state));
}

AudioOutput AudioService::open_output(std::uint32_t now) {
    const auto lock = impl_->owner_lock();
    if (impl_->last_sample_time) now = std::max(now, *impl_->last_sample_time);
    if (const auto clock = impl_->fades.clock()) now = std::max(now, *clock);
    for (const auto& item : impl_->tracks)
        if (item.second.play_fade && item.second.play_fade->clock)
            now = std::max(now, *item.second.play_fade->clock);
    auto output = open_output();
    impl_->sample_clock = Impl::SampleClock{now, 0};
    return output;
}

void AudioService::close_output() {
    const auto lock = impl_->owner_lock();
    Mutation mutation(impl_->mutating);
    impl_->detach_output();
}

bool AudioService::output_open() const {
    const auto lock = impl_->owner_lock();
    return impl_->output_attached;
}

AudioOutput::AudioOutput(std::shared_ptr<State> state) : state_(std::move(state)) {}
AudioOutput::~AudioOutput() { close(); }
AudioOutput::AudioOutput(AudioOutput&& other) noexcept : state_(std::move(other.state_)) {}
AudioOutput& AudioOutput::operator=(AudioOutput&& other) noexcept {
    if (this != &other) {
        close();
        state_ = std::move(other.state_);
    }
    return *this;
}

bool AudioOutput::active() const {
    if (!state_) return false;
    const auto& service = *state_->service;
    std::lock_guard<std::recursive_mutex> lock(service.access);
    return service.alive && service.output_attached && service.output_generation == state_->generation;
}

void AudioOutput::close() {
    if (!state_) return;
    auto& service = *state_->service;
    std::lock_guard<std::recursive_mutex> lock(service.access);
    Mutation mutation(service.mutating);
    if (service.output_generation == state_->generation) service.detach_output();
}

AudioMixResult AudioOutput::mix(std::size_t frames) {
    if (!state_) throw std::logic_error("audio output is empty");
    auto& service = *state_->service;
    std::lock_guard<std::recursive_mutex> lock(service.access);
    if (!service.alive || !service.output_attached || service.output_generation != state_->generation)
        throw std::logic_error("audio output has been retired");
    const auto consumer = std::this_thread::get_id();
    if (service.output_consumer && *service.output_consumer != consumer)
        throw std::logic_error("audio output requires its selected consumer thread");
    // Use the original bounded mixer, including allocation-before-consumption
    // and EOF-pending semantics. No completion callback runs on this thread.
    auto result = service.sample_clock ? service.mix_timed(frames) : service.mix(frames);
    if (frames) service.output_consumer = consumer;
    return result;
}

std::vector<AudioHandle> AudioService::pump_completions() {
    const auto lock = impl_->owner_lock();
    Mutation mutation(impl_->mutating);
    std::size_t count = 0;
    for (const auto& entry : impl_->tracks) if (entry.second.pending) ++count;
    std::vector<AudioHandle> completed;
    completed.reserve(count);
    for (const auto& entry : impl_->tracks)
        if (entry.second.pending) completed.push_back(entry.first);
    for (auto handle : completed) impl_->tracks.find(handle)->second.pending = false;
    return completed;
}

AudioCheckpoint AudioService::export_checkpoint(std::size_t maximum_payload) const {
    const auto lock = impl_->owner_lock();
    Mutation mutation(impl_->mutating);
    const auto charge = impl_->check_checkpoint(impl_->tracks, impl_->names,
                                               impl_->default_handle, impl_->secondary_handle,
                                               impl_->next_handle, maximum_payload);
    if (charge.pcm != impl_->pcm_bytes)
        throw std::logic_error("audio PCM accounting disagrees with owned tracks");
    auto data = std::make_shared<AudioCheckpoint::Data>();
    data->owner = impl_->checkpoint_owner;
    data->tracks = impl_->tracks;
    data->names = impl_->names;
    data->default_handle = impl_->default_handle;
    data->secondary_handle = impl_->secondary_handle;
    data->pcm_bytes = charge.pcm;
    data->payload_bytes = charge.payload;
    data->next_handle = impl_->next_handle;
    AudioCheckpoint result;
    result.data_ = std::move(data);
    return result;
}

void AudioService::restore_checkpoint(const AudioCheckpoint& checkpoint, std::size_t maximum_payload) {
    const auto lock = impl_->owner_lock();
    Mutation mutation(impl_->mutating);
    if (!checkpoint.data_ || checkpoint.data_->owner != impl_->checkpoint_owner)
        throw std::invalid_argument("audio checkpoint requires its original service");
    const auto& data = *checkpoint.data_;
    if (impl_->next_handle && (!data.next_handle || data.next_handle > impl_->next_handle))
        throw std::invalid_argument("audio checkpoint handle sequence exceeds current lineage");
    const auto charge = impl_->check_checkpoint(data.tracks, data.names, data.default_handle,
                                              data.secondary_handle, data.next_handle, maximum_payload);
    if (charge.pcm != data.pcm_bytes || charge.payload != data.payload_bytes)
        throw std::invalid_argument("audio checkpoint payload accounting is inconsistent");
    auto staged_tracks = data.tracks;
    auto staged_names = data.names;
    for (auto& entry : staged_tracks)
        entry.second.coefficients = impl_->channels_for(entry.second);
    static_assert(noexcept(impl_->tracks.swap(staged_tracks)) && noexcept(impl_->names.swap(staged_names)),
                  "audio checkpoint publication requires nonthrowing map swaps");
    static_assert(std::is_nothrow_destructible_v<decltype(staged_tracks)>
                  && std::is_nothrow_destructible_v<decltype(staged_names)>
                  && std::is_nothrow_destructible_v<PcmSound>,
                  "audio checkpoint cleanup requires nonthrowing owned data destruction");
    // PCM uses only the default allocator and internally created shared owners;
    // publication and old-state cleanup cannot invoke a registered callback.
    impl_->tracks.swap(staged_tracks);
    impl_->names.swap(staged_names);
    impl_->default_handle = data.default_handle;
    impl_->secondary_handle = data.secondary_handle;
    impl_->pcm_bytes = charge.pcm;
    impl_->detach_output();
    impl_->sample_clock.reset(); impl_->last_sample_time.reset();
}

struct PortableAudioImport::Data {
    std::shared_ptr<const unsigned char> owner;
    const AudioFades* fade_target = nullptr;
    std::map<AudioHandle, AudioTrack> expected_tracks, tracks;
    std::map<std::string, AudioHandle, std::less<>> expected_names, names;
    std::optional<AudioHandle> expected_default, default_handle, expected_secondary, secondary_handle;
    AudioHandle expected_next = 1, next_handle = 1;
    std::int32_t expected_default_base_gain = 1000, expected_named_base_gain = 1000;
    std::size_t expected_pcm_bytes = 0, pcm_bytes = 0;
    AudioFades expected_fades{0}, fades{0};
    PortableAudioBindings bindings;
    PortableAudioFadeBindings fade_bindings;
};

namespace {
bool same_source(const AudioSourceDescriptor& a, const AudioSourceDescriptor& b) noexcept {
    return same_audio_source(a,b);
}
bool same_track(const AudioTrack& a, const AudioTrack& b) noexcept {
    if (a.sound != b.sound || a.cursor != b.cursor || a.playing != b.playing || a.pending != b.pending
        || a.options.loop != b.options.loop || a.options.gain != b.options.gain
        || a.options.pan != b.options.pan || a.options.fade_in_ms != b.options.fade_in_ms
        || a.options.start_time != b.options.start_time
        || a.stop_attenuation != b.stop_attenuation || a.play_fade.has_value() != b.play_fade.has_value()
        || a.default_manager != b.default_manager || a.system_gain != b.system_gain
        || a.source.has_value() != b.source.has_value()) return false;
    if (a.source && !same_source(*a.source, *b.source)) return false;
    return !a.play_fade || (a.play_fade->duration == b.play_fade->duration
        && a.play_fade->start == b.play_fade->start && a.play_fade->end == b.play_fade->end
        && a.play_fade->clock == b.play_fade->clock);
}
}

// This friend lives beside the existing PCM consumer's private track type.
// Portable values never expose Impl, its owner marker, shared PCM, or handles.
class PortableAudioAccess {
public:
    static PortableAudioState capture(const AudioService& audio, const AudioFades* external_fades,
        PortableAudioCaptureBindings* captured, PortableAudioLimits limits,
        PortableAudioFadeCaptureBindings* captured_fades) {
        auto& live = *audio.impl_;
        // Snapshot immutable owners, then release the mixer lock before doing
        // even a first-time portable PCM hash. Output can only retire these
        // handles; only this owner thread can create new ones.
        struct CaptureSource {
            AudioHandle handle;
            AudioSourceDescriptor identity;
            std::shared_ptr<const PcmSound> pcm;
        };
        std::vector<CaptureSource> captured_tracks;
        {
            const auto guard = live.owner_lock();
            captured_tracks.reserve(live.tracks.size());
            for (const auto& entry : live.tracks)
                if (entry.second.source)
                    captured_tracks.push_back({entry.first, *entry.second.source, entry.second.sound});
        }
        std::map<AudioHandle, AudioSourceDescriptor> origins;
        std::map<const PcmSound*, std::string> pcm_hashes;
        for (const auto& entry : captured_tracks) {
            origins.emplace(entry.handle, resolve_audio_source_identity(entry.identity));
            if (!pcm_hashes.count(entry.pcm.get()))
                pcm_hashes.emplace(entry.pcm.get(), portable_audio_pcm_sha1(*entry.pcm));
        }
        const auto lock = live.owner_lock();
        Mutation mutation(live.mutating);
        if (!limits.payload_bytes || limits.payload_bytes > PortableAudioLimits::maximum_payload_bytes)
            throw std::invalid_argument("invalid portable audio payload budget");
        const auto& fades=external_fades ? *external_fades : live.fades;
        const auto charge = live.check_checkpoint(live.tracks, live.names, live.default_handle, live.secondary_handle,
                                                  live.next_handle, std::numeric_limits<std::size_t>::max());
        if (charge.pcm != live.pcm_bytes) throw std::logic_error("portable audio PCM accounting is inconsistent");
        auto bindings = captured ? *captured : PortableAudioCaptureBindings{};
        if (bindings.size() > PortableAudioLimits::maximum_instances)
            throw std::length_error("portable audio capture seed exceeds the instance budget");
        std::set<std::uint64_t> used_ids;
        std::uint64_t highest = 0;
        for (const auto& binding : bindings) {
            lineage(live.next_handle, binding.first);
            if (!binding.second || !used_ids.insert(binding.second).second)
                throw std::invalid_argument("portable audio capture seed IDs must be nonzero and unique");
            highest = std::max(highest, binding.second);
        }
        const auto instance = [&](AudioHandle handle) {
            lineage(live.next_handle, handle);
            const auto found = bindings.find(handle);
            if (found != bindings.end()) return found->second;
            if (bindings.size() == PortableAudioLimits::maximum_instances)
                throw std::length_error("portable audio capture exceeds the instance budget");
            if (highest == std::numeric_limits<std::uint64_t>::max())
                throw std::overflow_error("portable audio archive instance sequence exhausted");
            const auto id = ++highest;
            bindings.emplace(handle, id);
            return id;
        };
        PortableAudioState state;
        state.output_sample_rate = live.limits.output_sample_rate;
        for (const auto& entry : live.tracks) instance(entry.first);
        for (const auto& entry : live.names) state.names.emplace(entry.first, instance(entry.second));
        if (live.default_handle) state.default_instance = instance(*live.default_handle);
        if (live.secondary_handle) state.secondary_instance = instance(*live.secondary_handle);
        PortableAudioFadeCaptureBindings fade_bindings;
        for (const auto& fade : fades.fades_) {
            const auto id = state.fades.size() + 1;
            if (!fade.id || !fade_bindings.emplace(fade.id, id).second)
                throw std::logic_error("audio fade owner has an invalid registration identity");
            state.fades.push_back({instance(fade.handle), fade.parameter, fade.from, fade.to,
                                  fade.duration, fade.start, fade.end, fade.completion,
                                  id, fade.phase, fade.current});
        }
        state.fade_clock = fades.now_;
        std::size_t intrinsic_bytes = 0;
        for (const auto& binding : bindings) {
            PortableAudioInstance saved{binding.second, {}};
            const auto found = live.tracks.find(binding.first);
            if (found != live.tracks.end()) {
                const auto& track = found->second;
                if (!track.source)
                    throw std::invalid_argument("portable audio requires an explicit origin for every retained PCM track");
                const auto& pcm = *track.sound;
                const auto& origin = origins.at(binding.first);
                if (origin.kind == AudioSourceKind::intrinsic
                    && pcm.samples.size() > limits.payload_bytes / 2)
                    throw std::length_error("portable audio payload budget exceeded");
                auto hash = pcm_hashes.find(&pcm);
                if (hash == pcm_hashes.end())
                    hash = pcm_hashes.emplace(&pcm, portable_audio_pcm_sha1(pcm)).first;
                const auto source = std::find_if(state.sources.begin(), state.sources.end(),
                    [&](const PortableAudioSource& candidate) {
                        return same_source(candidate.origin, origin)
                            && candidate.sample_rate == pcm.sample_rate && candidate.channels == pcm.channels
                            && candidate.frames == pcm.frames() && candidate.pcm_sha1 == hash->second
                            && candidate.loop_start_frame == pcm.loop_start_frame;
                    });
                std::uint64_t source_id;
                if (source != state.sources.end()) source_id = source->id;
                else {
                    source_id = state.sources.size() + 1;
                    PortableAudioSource added{source_id, origin, pcm.sample_rate, pcm.channels,
                                             pcm.frames(), hash->second, {}};
                    added.loop_start_frame = pcm.loop_start_frame;
                    if (origin.kind == AudioSourceKind::intrinsic) {
                        if (pcm.samples.size() > (limits.payload_bytes - intrinsic_bytes) / 2)
                            throw std::length_error("portable audio payload budget exceeded");
                        intrinsic_bytes += pcm.samples.size() * 2;
                        added.intrinsic_samples = pcm.samples;
                    }
                    state.sources.push_back(std::move(added));
                }
                saved.track = PortableAudioTrack{source_id, track.cursor, track.playing, track.pending,
                                                 track.options, track.stop_attenuation, {},
                                                 track.default_manager, track.system_gain};
                if (track.play_fade) {
                    const auto& fade = *track.play_fade;
                    saved.track->play_fade = PortableAudioPlayFade{fade.duration, fade.start, fade.end, fade.clock};
                }
            }
            state.instances.push_back(std::move(saved));
        }
        portable_audio_payload_bytes(state, limits);
        if (captured) captured->swap(bindings);
        if (captured_fades) captured_fades->swap(fade_bindings);
        return state;
    }

    static PortableAudioImport prepare(AudioService& audio, AudioFades& fades,
        const PortableAudioState& state, const PortableAudioResourceSources& resources,
        PortableAudioLimits limits) {
        auto& live = *audio.impl_;
        const auto lock = live.owner_lock();
        Mutation mutation(live.mutating);
        if (live.output_attached)
            throw std::logic_error("portable audio preparation requires a closed output");
        portable_audio_payload_bytes(state, limits);
        if (state.output_sample_rate != live.limits.output_sample_rate)
            throw std::invalid_argument("portable audio import requires the captured output sample rate");
        if (state.names.size() > live.limits.maximum_names || state.fades.size() > fades.maximum_fades_)
            throw std::length_error("portable audio import name/curve budget exceeded");
        std::size_t track_count = 0, play_fade_count = 0, required_pcm = 0;
        for (const auto& instance : state.instances) {
            if (!instance.track) continue;
            if (++track_count > live.limits.maximum_tracks)
                throw std::length_error("portable audio import track budget exceeded");
            if (instance.track->play_fade && ++play_fade_count > live.limits.maximum_play_fades)
                throw std::length_error("portable audio import play-ramp budget exceeded");
            const auto source = std::find_if(state.sources.begin(), state.sources.end(),
                [&](const PortableAudioSource& candidate) { return candidate.id == instance.track->source; });
            const auto resolved=resources.find(source->id);
            const bool resource=source->origin.kind==AudioSourceKind::resource;
            if (resource && resolved==resources.end()) throw std::invalid_argument("portable audio import resource is missing");
            const auto cost=resource ? resolved->second.pcm.storage().total() : source->intrinsic_samples.size()*sizeof(std::int16_t);
            if (cost > live.limits.maximum_pcm_bytes - required_pcm)
                throw std::length_error("portable audio import PCM budget exceeded");
            required_pcm += static_cast<std::size_t>(cost);
        }
        auto data = std::make_unique<PortableAudioImport::Data>();
        data->owner = live.checkpoint_owner;
        data->fade_target = &fades;
        data->expected_tracks = live.tracks;
        data->expected_names = live.names;
        data->expected_default = live.default_handle;
        data->expected_secondary = live.secondary_handle;
        data->expected_default_base_gain = live.default_base_gain;
        data->expected_named_base_gain = live.named_base_gain;
        data->expected_next = live.next_handle;
        data->expected_pcm_bytes = live.pcm_bytes;
        data->expected_fades = fades;
        data->fades = AudioFades(fades.maximum_fades_);
        data->fades.next_id_ = fades.next_id_;
        data->next_handle = live.next_handle;
        std::map<std::uint64_t, std::shared_ptr<const PcmSound>> sources;
        std::size_t required_resources = 0;
        for (const auto& source : state.sources) {
            PcmSound pcm;
            if (source.origin.kind == AudioSourceKind::resource) {
                ++required_resources;
                const auto decoded = resources.find(source.id);
                if (decoded == resources.end() ||
                    !same_source(resolve_audio_source_identity(decoded->second.origin), source.origin))
                    throw std::invalid_argument("portable audio import resource origin is missing or changed");
                const auto& supplied = decoded->second.pcm;
                if (supplied.sample_rate != source.sample_rate || supplied.channels != source.channels
                    || supplied.frames() != source.frames || supplied.loop_start_frame != source.loop_start_frame
                    || portable_audio_pcm_sha1(supplied) != source.pcm_sha1)
                    throw std::invalid_argument("portable audio import decoded PCM identity changed");
                pcm = decoded->second.pcm;
                // The original Portable digest is now validated and stored
                // on the track. A flat PCM copy needs no encoded snapshot.
                pcm.encoded_source.reset();
            } else pcm = PcmSound{source.sample_rate, source.channels, source.intrinsic_samples,
                static_cast<std::size_t>(source.loop_start_frame)};
            sources.emplace(source.id, std::make_shared<const PcmSound>(std::move(pcm)));
        }
        if (resources.size() != required_resources)
            throw std::invalid_argument("portable audio import has unexpected decoded resources");
        for (const auto& instance : state.instances) {
            if (!data->next_handle) throw std::overflow_error("audio handle sequence exhausted during portable import");
            const auto handle = data->next_handle;
            data->next_handle = handle == std::numeric_limits<AudioHandle>::max() ? 0 : handle + 1;
            data->bindings.emplace(instance.id, handle);
            if (!instance.track) continue;
            const auto& track = *instance.track;
            const auto source = sources.find(track.source);
            const auto origin = std::find_if(state.sources.begin(), state.sources.end(),
                [&](const PortableAudioSource& candidate) { return candidate.id == track.source; });
            std::optional<PlayFade> play_fade;
            if (track.play_fade) {
                const auto& fade = *track.play_fade;
                play_fade = PlayFade{fade.duration, fade.start, fade.end, fade.clock};
            }
            const bool default_manager = track.default_manager.value_or(state.default_instance == instance.id);
            data->tracks.emplace(handle, AudioTrack{source->second, static_cast<std::size_t>(track.cursor),
                track.playing, track.pending_eof, track.playback,
                channel_coefficients(track.playback.gain, track.playback.pan, track.stop_attenuation,
                    default_manager ? live.default_base_gain : live.named_base_gain, track.system_gain),
                track.stop_attenuation, play_fade, origin->origin, default_manager, track.system_gain});
        }
        for (const auto& entry : state.names) data->names.emplace(entry.first, data->bindings.at(entry.second));
        if (state.default_instance) data->default_handle = data->bindings.at(*state.default_instance);
        if (state.secondary_instance) data->secondary_handle = data->bindings.at(*state.secondary_instance);
        data->fades.fades_.reserve(state.fades.size());
        for (const auto& fade : state.fades) {
            auto& next = data->fades.next_id_;
            if (!next) throw std::overflow_error("audio fade registration sequence exhausted during portable import");
            const auto id = next;
            next = id == std::numeric_limits<AudioFadeId>::max() ? 0 : id + 1;
            const auto phase = fade.phase.value_or(!fade.start && !fade.end
                ? AudioFadePhase::reserved : AudioFadePhase::active);
            auto current = fade.from;
            // Legacy v1/v2 stored the original unedited linear receiver only.
            // Reconstruct its last sampled integer; v3 preserves the real cache,
            // which can differ after a legal endpoint edit before the next tick.
            if (fade.current) current = *fade.current;
            else if (phase == AudioFadePhase::active && *state.fade_clock > fade.start) {
                const auto slope = (static_cast<double>(fade.to) - fade.from) / fade.duration;
                current = static_cast<std::int32_t>(std::fma(slope,
                    static_cast<double>(*state.fade_clock - fade.start), static_cast<double>(fade.from)));
            }
            data->fades.fades_.push_back({data->bindings.at(fade.instance), fade.parameter, fade.from, fade.to,
                fade.duration, fade.start, fade.end, fade.completion, id, phase, current});
            if (state.version >= 3) data->fade_bindings.emplace(fade.id, id);
        }
        data->fades.now_ = state.fade_clock;
        const auto charge = live.check_checkpoint(data->tracks, data->names, data->default_handle, data->secondary_handle,
                                                  data->next_handle, std::numeric_limits<std::size_t>::max());
        data->pcm_bytes = charge.pcm;
        PortableAudioImport result;
        result.data_ = std::move(data);
        return result;
    }

    static void publish(PortableAudioImport::Data& data, AudioService& audio, AudioFades& fades) {
        auto& live = *audio.impl_;
        const auto lock = live.owner_lock();
        Mutation mutation(live.mutating);
        if (live.output_attached)
            throw std::logic_error("portable audio publication requires a closed output");
        if (data.owner != live.checkpoint_owner || data.fade_target != &fades)
            throw std::invalid_argument("portable audio import requires its prepared destination owner");
        if (live.next_handle != data.expected_next || live.names != data.expected_names
            || live.default_handle != data.expected_default || live.secondary_handle != data.expected_secondary
            || live.default_base_gain != data.expected_default_base_gain
            || live.named_base_gain != data.expected_named_base_gain
            || live.pcm_bytes != data.expected_pcm_bytes
            || live.tracks.size() != data.expected_tracks.size() || !same_fades(fades, data.expected_fades))
            throw std::invalid_argument("portable audio destination changed after preparation");
        auto a = live.tracks.begin();
        for (auto b = data.expected_tracks.begin(); b != data.expected_tracks.end(); ++b, ++a)
            if (a->first != b->first || !same_track(a->second, b->second))
                throw std::invalid_argument("portable audio destination changed after preparation");
        static_assert(noexcept(live.tracks.swap(data.tracks)) && noexcept(live.names.swap(data.names))
            && std::is_nothrow_move_assignable_v<AudioFades>, "portable audio publication must not throw");
        live.tracks.swap(data.tracks);
        live.names.swap(data.names);
        live.default_handle = data.default_handle;
        live.secondary_handle = data.secondary_handle;
        live.pcm_bytes = data.pcm_bytes;
        live.next_handle = data.next_handle;
        fades = std::move(data.fades);
        live.sample_clock.reset(); live.last_sample_time.reset();
    }
private:
    static void lineage(AudioHandle next, AudioHandle handle) {
        if (!handle || (next && handle >= next))
            throw std::invalid_argument("portable audio capture handle is outside the source-service lineage");
    }
    static bool same_fades(const AudioFades& a, const AudioFades& b) noexcept {
        if (a.maximum_fades_ != b.maximum_fades_ || a.now_ != b.now_ || a.next_id_ != b.next_id_
            || a.fades_.size() != b.fades_.size())
            return false;
        for (std::size_t i = 0; i < a.fades_.size(); ++i) {
            const auto& x = a.fades_[i]; const auto& y = b.fades_[i];
            if (x.handle != y.handle || x.parameter != y.parameter || x.from != y.from || x.to != y.to
                || x.duration != y.duration || x.start != y.start || x.end != y.end || x.completion != y.completion
                || x.id != y.id || x.phase != y.phase || x.current != y.current)
                return false;
        }
        return true;
    }
};

PortableAudioImport::PortableAudioImport() = default;
PortableAudioImport::~PortableAudioImport() = default;
PortableAudioImport::PortableAudioImport(PortableAudioImport&&) noexcept = default;
PortableAudioImport& PortableAudioImport::operator=(PortableAudioImport&&) noexcept = default;
bool PortableAudioImport::ready() const noexcept { return static_cast<bool>(data_); }
const PortableAudioBindings& PortableAudioImport::bindings() const {
    if (!data_) throw std::logic_error("portable audio import is not prepared");
    return data_->bindings;
}
const PortableAudioFadeBindings& PortableAudioImport::fade_bindings() const {
    if (!data_) throw std::logic_error("portable audio import is not prepared");
    return data_->fade_bindings;
}
void PortableAudioImport::cancel() noexcept { data_.reset(); }
void PortableAudioImport::publish(AudioService& audio, AudioFades& fades) {
    if (!data_) throw std::logic_error("portable audio import is not prepared");
    PortableAudioAccess::publish(*data_, audio, fades);
    data_.reset();
}
PortableAudioState export_portable_audio_state(const AudioService& audio, const AudioFades& fades,
    PortableAudioCaptureBindings* captured, PortableAudioLimits limits,
    PortableAudioFadeCaptureBindings* captured_fades) {
    return PortableAudioAccess::capture(audio, &fades, captured, limits, captured_fades);
}
PortableAudioState export_service_audio_state(const AudioService& audio,PortableAudioCaptureBindings* captured,
                                             PortableAudioLimits limits) {
    return PortableAudioAccess::capture(audio,nullptr,captured,limits,nullptr);
}
PortableAudioImport prepare_portable_audio_import(AudioService& audio, AudioFades& fades,
    const PortableAudioState& state, const PortableAudioResourceSources& resources, PortableAudioLimits limits) {
    return PortableAudioAccess::prepare(audio, fades, state, resources, limits);
}
}
