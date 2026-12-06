// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/portable_audio.hpp"
#include "audio_encoded_digest.hpp"
#include <array>
#include <deque>
#include <mutex>
#include "sha1.hpp"
#include <algorithm>
#include <istream>
#include <limits>
#include <set>
#include <stdexcept>
#include <streambuf>

namespace selenis {
namespace {
void digest(std::string_view value) {
    if (value.size() != 40 || value.find_first_not_of("0123456789abcdef") != std::string_view::npos)
        throw std::invalid_argument("portable audio requires a canonical SHA1 content identity");
}
void hash_u64(SHA1& hash, std::uint64_t value) {
    std::string bytes(8, '\0');
    for (unsigned i = 0; i < 8; ++i) bytes[i] = static_cast<char>(value >> (8 * i));
    hash.update(bytes);
}
class AudioByteView final : public std::streambuf {
public:
    explicit AudioByteView(std::string_view bytes) {
        if (bytes.empty()) return;
        // std::streambuf's get area requires a char pointer. This buffer
        // exposes no writes and never modifies the borrowed bytes.
        auto* start = const_cast<char*>(bytes.data());
        setg(start, start, start + bytes.size());
    }
};

class AudioDigestStream final : public std::streambuf {
public:
    explicit AudioDigestStream(const ResourceStream& stream) : stream_(stream) {}

private:
    int_type underflow() override {
        if (position_ == stream_.size()) return traits_type::eof();
        const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(stream_.size() - position_,
            std::min(buffer_.size(), stream_.max_read_bytes())));
        if (stream_.read_at(position_, buffer_.data(), count) != count)
            throw std::runtime_error("sound identity stream ended before its owned extent");
        position_ += count;
        setg(buffer_.data(), buffer_.data(), buffer_.data() + count);
        return traits_type::to_int_type(*gptr());
    }
    const ResourceStream& stream_;
    std::uint64_t position_ = 0;
    std::array<char, 16 * 1024> buffer_{};
};

std::string stream_sha1(std::streambuf& buffer) {
    std::istream stream(&buffer);
    stream.exceptions(std::ios::badbit);
    SHA1 hash;
    hash.update(stream);
    return hash.final();
}
template<class Read> std::string hash_pcm(std::uint32_t rate,std::uint16_t channels,
                                         std::size_t frames,Read read) {
    SHA1 hash;
    hash.update("Selenis portable PCM16 identity v1");
    hash_u64(hash, rate); hash_u64(hash, channels); hash_u64(hash, frames);
    std::string bytes;
    bytes.reserve(4096);
    for (std::size_t first=0;first<frames;) {
      const auto count=std::min<std::size_t>(frames-first,1024);
      const auto* samples=read(first,count);
      for (std::size_t i=0;i<count*channels;++i) {
        const auto sample=samples[i];
        const auto bits = static_cast<std::uint16_t>(sample);
        bytes.push_back(static_cast<char>(bits & 255));
        bytes.push_back(static_cast<char>(bits >> 8));
        if (bytes.size() == 4096) { hash.update(bytes); bytes.clear(); }
      }
      first+=count;
    }
    if (!bytes.empty()) hash.update(bytes);
    return hash.final();
}
std::string pcm_digest(std::uint32_t rate,std::uint16_t channels,const std::vector<std::int16_t>& samples) {
    if (!rate || (channels!=1 && channels!=2) || samples.size()%channels)
        throw std::invalid_argument("portable audio identity requires whole mono/stereo PCM16 frames");
    return hash_pcm(rate,channels,samples.size()/channels,
        [&](std::size_t first,std::size_t){return samples.data()+first*channels;});
}
struct Charge {
    explicit Charge(PortableAudioLimits limits) : limit(limits.payload_bytes) {
        if (!limit || limit > PortableAudioLimits::maximum_payload_bytes)
            throw std::invalid_argument("invalid portable audio payload budget");
    }
    void add(std::size_t count) {
        if (count > limit - total) throw std::length_error("portable audio payload budget exceeded");
        total += count;
    }
    std::size_t limit, total = 0;
};
void name(std::string_view value) {
    if (value.empty() || value.size() > 256)
        throw std::invalid_argument("portable audio name requires 1..256 printable ASCII bytes");
    for (unsigned char byte : value)
        if (byte < 0x20 || byte > 0x7e)
            throw std::invalid_argument("portable audio name requires printable ASCII");
}
void play_fade(const PortableAudioPlayFade& fade, const AudioPlaybackOptions& playback) {
    if (!fade.duration || fade.duration != playback.fade_in_ms
        || fade.duration > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())
        || (fade.clock && (*fade.clock < fade.start || *fade.clock >= fade.end))
        || (fade.clock && (fade.duration > std::numeric_limits<std::uint32_t>::max() - fade.start
                          || fade.end != fade.start + fade.duration))
        || (!fade.clock && (fade.start || fade.end)))
        throw std::invalid_argument("portable audio has an invalid play-ramp state");
}
void external_fade(const PortableAudioFade& fade, std::optional<std::uint32_t> clock, std::uint32_t version) {
    const auto parameter = fade.parameter;
    if (parameter != AudioFadeParameter::gain && parameter != AudioFadeParameter::pan
        && parameter != AudioFadeParameter::stop_gain)
        throw std::invalid_argument("portable audio has an unknown fade parameter");
    if (parameter == AudioFadeParameter::stop_gain) {
        if (fade.from < 0 || fade.from > 1000 || fade.to != 0
            || (fade.completion != AudioFadeCompletion::stop && fade.completion != AudioFadeCompletion::retire))
            throw std::invalid_argument("portable audio has an invalid timed-stop curve");
    } else if (fade.completion != AudioFadeCompletion::keep_playing)
        throw std::invalid_argument("portable audio gain/pan fade cannot stop or retire");
    if (!fade.duration || fade.duration > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()))
        throw std::invalid_argument("portable audio fade requires positive int32 duration");
    if (version < 3) {
        if (fade.id || fade.phase || fade.current)
            throw std::invalid_argument("legacy portable audio cannot retain registration metadata");
    } else {
        if (!fade.id || !fade.phase || !fade.current)
            throw std::invalid_argument("portable audio registration requires identity/phase/current output");
        if (parameter == AudioFadeParameter::stop_gain && (*fade.current < 0 || *fade.current > 1000))
            throw std::invalid_argument("portable timed-stop registration has an invalid sampled attenuation");
        if (*fade.phase == AudioFadePhase::reserved) {
            if (fade.start || fade.end || *fade.current != fade.from)
                throw std::invalid_argument("reserved portable audio registration was already sampled");
        } else if (*fade.phase == AudioFadePhase::active) {
            if (!clock || (!fade.start && !fade.end))
                throw std::invalid_argument("active portable audio registration has no sampled clock/anchor");
        } else throw std::invalid_argument("unknown portable audio registration phase");
    }
    // A newly scheduled curve can be unanchored while another curve retains an
    // epoch. An advance at zero retains the native zero-start sentinel/end.
    if (!fade.start && !fade.end) return;
    if (!clock || fade.duration > std::numeric_limits<std::uint32_t>::max() - fade.start
        || fade.end != fade.start + fade.duration || *clock < fade.start || *clock >= fade.end
        || (!fade.start && *clock != 0))
        throw std::invalid_argument("portable audio has an invalid external-fade clock");
}
}

AudioEncodedDigest::AudioEncodedDigest(std::unique_ptr<ResourceStream> stream,
    std::shared_ptr<const void> owner)
    : stream_(std::move(stream)), immutable_owner_(std::move(owner)) {
    if (!stream_ || !immutable_owner_) throw std::invalid_argument("sound identity requires an immutable resource owner");
}

void AudioEncodedDigest::remember(const std::shared_ptr<const std::string>& bytes) {
    decoder_bytes_ = bytes;
    if (!stream_) owned_ = bytes;
}

const std::string& AudioEncodedDigest::sha1() const {
    std::call_once(computed_, [this] {
        if (const auto bytes = decoder_bytes_.lock()) {
            AudioByteView view(*bytes);
            value_ = stream_sha1(view);
        } else {
            if (!stream_) throw std::logic_error("sound identity has no encoded bytes");
            AudioDigestStream view(*stream_);
            value_ = stream_sha1(view);
        }
        stream_.reset();
        immutable_owner_.reset();
    });
    return value_;
}

void validate_audio_source(const AudioSourceDescriptor& source) {
    const auto validate_digest = [](const auto& pending, std::string_view value) {
        if (!pending) digest(value);
        else if (!value.empty()) throw std::invalid_argument("sound identity has both resolved and deferred digests");
    };
    if (source.kind == AudioSourceKind::intrinsic) {
        if (!source.resource_key.empty() || !source.encoded_sha1.empty() || source.continuation || source.pending_sha1)
            throw std::invalid_argument("intrinsic audio source cannot claim an encoded resource");
    } else if (source.kind == AudioSourceKind::resource) {
        if (source.resource_key.empty() || source.resource_key.size() > 1024
            || source.resource_key.find('\0') != std::string::npos)
            throw std::invalid_argument("resource audio source requires a bounded non-NUL resolved key");
        validate_digest(source.pending_sha1, source.encoded_sha1);
        if (source.continuation) {
            const auto& part = *source.continuation;
            if (part.resource_key.empty() || part.resource_key.size() > 1024
                || part.resource_key.find('\0') != part.resource_key.npos)
                throw std::invalid_argument("audio continuation requires a bounded resource key");
            validate_digest(part.pending_sha1, part.encoded_sha1);
        }
    } else throw std::invalid_argument("unknown portable audio source kind");
}
bool same_audio_source(const AudioSourceDescriptor& a, const AudioSourceDescriptor& b) noexcept {
    if (a.kind != b.kind || a.resource_key != b.resource_key || a.encoded_sha1 != b.encoded_sha1
        || a.pending_sha1 != b.pending_sha1 || bool(a.continuation) != bool(b.continuation)) return false;
    return !a.continuation || (a.continuation->resource_key == b.continuation->resource_key
        && a.continuation->encoded_sha1 == b.continuation->encoded_sha1
        && a.continuation->pending_sha1 == b.continuation->pending_sha1);
}
AudioSourceDescriptor resolve_audio_source_identity(const AudioSourceDescriptor& source) {
    validate_audio_source(source);
    auto result = source;
    if (result.pending_sha1) {
        result.encoded_sha1 = result.pending_sha1->sha1();
        result.pending_sha1.reset();
    }
    if (result.continuation && result.continuation->pending_sha1) {
        auto& part = *result.continuation;
        part.encoded_sha1 = part.pending_sha1->sha1();
        part.pending_sha1.reset();
    }
    return result;
}
AudioSourceDescriptor resource_audio_source(std::string_view key, std::string_view bytes) {
    if (bytes.size() > AudioDecodeLimits{}.maximum_encoded_bytes)
        throw std::length_error("resource audio identity exceeds the encoded byte budget");
    AudioSourceDescriptor result{AudioSourceKind::resource, std::string(key), {}};
    // Validate key before hashing; use the canonical placeholder only locally.
    result.encoded_sha1.assign(40, '0');
    validate_audio_source(result);
    AudioByteView view(bytes);
    result.encoded_sha1 = stream_sha1(view);
    return result;
}
AudioSourceDescriptor intrinsic_audio_source() { return {}; }
std::string portable_audio_pcm_sha1(const PcmSound& sound) {
    if (sound.windowed) {
        if (!sound.valid_window() || (sound.channels!=1 && sound.channels!=2))
            throw std::invalid_argument("portable audio window metadata mismatch");
        // Content-derived (never archive-supplied) identities survive a fresh
        // resource open. Cache only small digests, never audio or decoder state.
        static std::mutex guard;
        static std::deque<std::pair<std::string,std::string>> known;
        const auto key=sound.windowed->identity_key();
        {
            std::lock_guard<std::mutex> lock(guard);
            for (const auto& entry:known) if (entry.first==key) return entry.second;
        }
        auto independent=sound.windowed->independent();
        std::array<std::int16_t,2048> window;
        auto digest=hash_pcm(sound.sample_rate,sound.channels,sound.frames(),[&](std::size_t first,std::size_t count){
            independent->read(first,count,window.data());return window.data();
        });
        std::lock_guard<std::mutex> lock(guard);
        if (known.size()==128) known.pop_front();
        known.emplace_back(key,digest);return digest;
    }
    return pcm_digest(sound.sample_rate, sound.channels, sound.samples);
}

std::size_t portable_audio_payload_bytes(const PortableAudioState& state, PortableAudioLimits limits) {
    Charge charge(limits);
    if ((state.version < 1 || state.version > PortableAudioState::current_version) || !state.output_sample_rate)
        throw std::invalid_argument("unsupported portable audio version/output sample rate");
    if (state.sources.size() > PortableAudioLimits::maximum_instances
        || state.instances.size() > PortableAudioLimits::maximum_instances
        || state.names.size() > PortableAudioLimits::maximum_instances
        || state.fades.size() > 4096)
        throw std::length_error("portable audio source/instance/name/curve count budget exceeded");
    if (state.version < 3 && state.secondary_instance)
        throw std::invalid_argument("legacy portable audio cannot retain a secondary default slot");
    if (state.secondary_instance && state.secondary_instance == state.default_instance)
        throw std::invalid_argument("portable audio primary and secondary slots must be distinct");
    charge.add(32);
    std::map<std::uint64_t, const PortableAudioSource*> sources;
    for (const auto& source : state.sources) {
        if (!source.id || !sources.emplace(source.id, &source).second)
            throw std::invalid_argument("portable audio source IDs must be nonzero and unique");
        validate_audio_source(source.origin);
        if (source.origin.pending_sha1 ||
            (source.origin.continuation && source.origin.continuation->pending_sha1))
            throw std::invalid_argument("portable audio requires resolved source identities");
        digest(source.pcm_sha1);
        if ((source.loop_start_frame && source.loop_start_frame >= source.frames)
            || (source.origin.continuation && !source.loop_start_frame)
            || (state.version < 4 && (source.loop_start_frame || source.origin.continuation)))
            throw std::invalid_argument("portable audio continuation or legacy source metadata is invalid");
        if (source.sample_rate != state.output_sample_rate || (source.channels != 1 && source.channels != 2)
            || source.frames > std::numeric_limits<std::size_t>::max() / source.channels)
            throw std::invalid_argument("portable audio source has an invalid PCM shape");
        charge.add(72 + source.origin.resource_key.size() + source.origin.encoded_sha1.size());
        if (state.version >= 4) charge.add(9);
        if (source.origin.continuation) charge.add(8 + source.origin.continuation->resource_key.size()
            + source.origin.continuation->encoded_sha1.size());
        if (source.origin.kind == AudioSourceKind::intrinsic) {
            if (source.frames * source.channels != source.intrinsic_samples.size())
                throw std::invalid_argument("portable audio intrinsic PCM shape disagrees with its sample payload");
            if (source.intrinsic_samples.size() > std::numeric_limits<std::size_t>::max() / 2)
                throw std::length_error("portable audio intrinsic sample extent overflow");
            charge.add(source.intrinsic_samples.size() * 2);
            if (pcm_digest(source.sample_rate, source.channels, source.intrinsic_samples) != source.pcm_sha1)
                throw std::invalid_argument("portable audio intrinsic PCM identity disagrees with its payload");
        } else if (!source.intrinsic_samples.empty())
            throw std::invalid_argument("resource portable audio source cannot carry intrinsic PCM");
    }
    std::set<std::uint64_t> instances, referenced_sources;
    for (const auto& instance : state.instances) {
        if (!instance.id || !instances.insert(instance.id).second)
            throw std::invalid_argument("portable audio instance IDs must be nonzero and unique");
        charge.add(12);
        if (!instance.track) continue;
        const auto& track = *instance.track;
        if ((state.version >= 3 && !track.default_manager)
            || (state.version < 3 && (track.system_gain != 1000
                || (track.default_manager && *track.default_manager != (state.default_instance == instance.id)))))
            throw std::invalid_argument("portable audio manager/system group is not representable in this version");
        if (state.version == 1 && track.playback.start_time)
            throw std::invalid_argument("portable audio version 1 cannot retain a playback-origin clock");
        const auto source = sources.find(track.source);
        if (source == sources.end() || track.cursor > source->second->frames
            || (track.playback.loop && !source->second->frames)
            || track.playback.fade_in_ms > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())
            || track.stop_attenuation < 0 || track.stop_attenuation > 1000
            || (track.pending_eof && (track.playing || track.playback.loop || track.cursor != source->second->frames)))
            throw std::invalid_argument("portable audio has an invalid track/source/cursor/EOF state");
        referenced_sources.insert(track.source);
        charge.add(44);
        if (state.version >= 2) charge.add(track.playback.start_time ? 5 : 1);
        if (state.version >= 3) charge.add(5);
        if (track.play_fade) { play_fade(*track.play_fade, track.playback); charge.add(20); }
    }
    if (referenced_sources.size() != sources.size())
        throw std::invalid_argument("portable audio has an unreferenced source");
    const auto reference = [&](std::uint64_t id) {
        if (!instances.count(id)) throw std::invalid_argument("portable audio binding refers to a missing instance");
    };
    for (const auto& binding : state.names) {
        name(binding.first); reference(binding.second); charge.add(12 + binding.first.size());
    }
    const auto slot_reference = [&](std::uint64_t id) {
        reference(id);
        const auto found = std::find_if(state.instances.begin(), state.instances.end(),
            [&](const PortableAudioInstance& value) { return value.id == id; });
        if (found->track && !found->track->default_manager.value_or(state.default_instance == id))
            throw std::invalid_argument("portable audio default slot belongs to another manager");
        charge.add(8);
    };
    if (state.default_instance) slot_reference(*state.default_instance);
    if (state.secondary_instance) slot_reference(*state.secondary_instance);
    if (state.fades.empty() && state.fade_clock)
        throw std::invalid_argument("empty portable audio fades cannot retain a clock epoch");
    std::set<std::pair<std::uint64_t, AudioFadeParameter>> fade_groups;
    std::uint64_t fade_id = 0;
    for (const auto& fade : state.fades) {
        reference(fade.instance); external_fade(fade, state.fade_clock, state.version);
        if (state.version >= 3 && fade.id != ++fade_id)
            throw std::invalid_argument("portable audio registration IDs must be dense and ordered");
        if (!fade_groups.emplace(fade.instance, fade.parameter).second)
            throw std::invalid_argument("portable audio has duplicate curves for an instance/group");
        charge.add(state.version >= 3 ? 56 : 40);
    }
    return charge.total;
}
}
