// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/portable_audio_wire.hpp"
#include "portable_value_io.hpp"
#include "sha1.hpp"
#include <array>
#include <istream>
#include <limits>
#include <stdexcept>
#include <streambuf>

namespace selenis {
namespace {
using portable_detail::ValueReader;
constexpr std::string_view magic{"SELAUDI\0", 8};
constexpr std::uint32_t wire_version = 4;
constexpr std::size_t header_bytes = 56;
constexpr std::size_t maximum_count = PortableAudioLimits::maximum_instances;
static_assert(maximum_count == 4096);
static_assert(PortableAudioWireLimits::maximum_wire_bytes >= PortableAudioLimits::maximum_payload_bytes + 24);

void invalid(const char* message) { throw std::invalid_argument(message); }
void bound(std::uint64_t value, std::uint64_t limit, const char* message) {
    if (value > limit) throw std::length_error(message);
}
void check_limits(PortableAudioWireLimits limits) {
    if (!limits.wire_bytes || limits.wire_bytes > PortableAudioWireLimits::maximum_wire_bytes
        || !limits.state.payload_bytes || limits.state.payload_bytes > PortableAudioLimits::maximum_payload_bytes)
        invalid("invalid portable audio wire/state budget");
}
struct Charge {
    std::size_t limit, total = 0;
    void add(std::size_t bytes) {
        if (bytes > limit - total) throw std::length_error("portable audio logical payload budget exceeded");
        total += bytes;
    }
};
void digest(std::string_view bytes) {
    if (bytes.size() != 40 || bytes.find_first_not_of("0123456789abcdef") != bytes.npos)
        invalid("portable audio wire requires canonical SHA1 identities");
}
void name(std::string_view bytes) {
    if (bytes.empty() || bytes.size() > 256) invalid("invalid portable audio name length");
    for (const unsigned char byte : bytes)
        if (byte < 32 || byte > 126) invalid("portable audio name is not printable ASCII");
}
// std::streambuf exposes mutable get pointers, but SHA1 only reads this view.
// Its existing vendor implementation uses a bounded 64-byte working buffer;
// neither the PCM payload nor a complete encoded stream is copied for hashing.
class BorrowedBuffer : public std::streambuf {
public:
    explicit BorrowedBuffer(std::string_view bytes) {
        auto* first = bytes.empty() ? &empty_ : const_cast<char*>(bytes.data());
        setg(first, first, first + bytes.size());
    }
private:
    char empty_ = 0;
};
void hash_bytes(SHA1& hash, std::string_view bytes) {
    BorrowedBuffer buffer(bytes); std::istream stream(&buffer); hash.update(stream);
}
void hash_number(SHA1& hash, std::uint64_t value) {
    char bytes[8];
    for (unsigned i = 0; i < 8; ++i) bytes[i] = static_cast<char>(value >> (i * 8));
    hash_bytes(hash, {bytes, 8});
}
void check_pcm_digest(std::string_view pcm, std::uint32_t rate, std::uint16_t channels,
    std::uint64_t frames, std::string_view identity) {
    SHA1 hash; hash_bytes(hash, "Selenis portable PCM16 identity v1");
    hash_number(hash, rate); hash_number(hash, channels); hash_number(hash, frames);
    hash_bytes(hash, pcm);
    if (hash.final() != identity) invalid("portable audio intrinsic PCM identity differs");
}
std::int16_t signed_sample(std::uint16_t value) {
    if (value <= INT16_MAX) return static_cast<std::int16_t>(value);
    return static_cast<std::int16_t>(-1 - static_cast<std::int16_t>(UINT16_MAX - value));
}
void check_play_fade(const PortableAudioPlayFade& fade, const AudioPlaybackOptions& playback) {
    if (!fade.duration || fade.duration != playback.fade_in_ms || fade.duration > INT32_MAX
        || (fade.clock && (*fade.clock < fade.start || *fade.clock >= fade.end))
        || (fade.clock && (fade.duration > UINT32_MAX - fade.start || fade.end != fade.start + fade.duration))
        || (!fade.clock && (fade.start || fade.end)))
        invalid("invalid portable audio play-ramp state");
}
void check_fade(const PortableAudioFade& fade, std::optional<std::uint32_t> clock, std::uint32_t version) {
    if (fade.parameter != AudioFadeParameter::gain && fade.parameter != AudioFadeParameter::pan
        && fade.parameter != AudioFadeParameter::stop_gain) invalid("unknown portable audio fade parameter");
    if (fade.parameter == AudioFadeParameter::stop_gain) {
        if (fade.from < 0 || fade.from > 1000 || fade.to != 0
            || (fade.completion != AudioFadeCompletion::stop && fade.completion != AudioFadeCompletion::retire))
            invalid("invalid portable audio timed-stop curve");
    } else if (fade.completion != AudioFadeCompletion::keep_playing)
        invalid("portable audio gain/pan curve cannot retire a sound");
    if (!fade.duration || fade.duration > INT32_MAX) invalid("invalid portable audio fade duration");
    if (version >= 3) {
        if (!fade.id || !fade.phase || !fade.current)
            invalid("portable audio registration requires identity/phase/current output");
        if (fade.parameter == AudioFadeParameter::stop_gain && (*fade.current < 0 || *fade.current > 1000))
            invalid("portable timed-stop registration has an invalid sampled attenuation");
        if (*fade.phase == AudioFadePhase::reserved) {
            if (fade.start || fade.end || *fade.current != fade.from)
                invalid("reserved portable audio registration was already sampled");
        } else if (*fade.phase == AudioFadePhase::active) {
            if (!clock || (!fade.start && !fade.end))
                invalid("active portable audio registration has no sampled clock/anchor");
        } else invalid("unknown portable audio registration phase");
    }
    if (!fade.start && !fade.end) return;
    if (!clock || fade.duration > UINT32_MAX - fade.start || fade.end != fade.start + fade.duration
        || *clock < fade.start || *clock >= fade.end || (!fade.start && *clock != 0))
        invalid("invalid portable audio external-fade clock");
}
struct SourceView { std::uint64_t id = 0, frames = 0; bool referenced = false; };
struct FadeGroup { std::uint64_t instance = 0; AudioFadeParameter parameter = AudioFadeParameter::gain; };
struct InstanceView { std::uint64_t id = 0; bool has_track = false, default_manager = false; };

std::size_t parse(std::string_view bytes, PortableAudioWireLimits limits, PortableAudioState* owned) {
    ValueReader reader(bytes);
    if (reader.take(8) != magic) invalid("unsupported portable audio magic");
    const auto format = reader.number(4), version = reader.number(4);
    if ((format < 1 || format > wire_version) || version != format)
        invalid("unsupported portable audio wire/DTO version");
    if (reader.number(8) != bytes.size() - header_bytes) invalid("portable audio body length differs");
    const auto rate = static_cast<std::uint32_t>(reader.number(4));
    const auto source_count = reader.number(4), instance_count = reader.number(4);
    const auto name_count = reader.number(4), fade_count = reader.number(4);
    const auto flags = reader.number(1);
    const std::uint64_t allowed_flags = version >= 3 ? 7 : 3;
    if (!rate || (flags & ~allowed_flags) || reader.number(3)) invalid("invalid portable audio header rate/flags/reserved");
    const auto clock_bits = static_cast<std::uint32_t>(reader.number(4));
    if (reader.number(4) || (!(flags & 2) && clock_bits)) invalid("invalid portable audio header clock/reserved");
    for (const auto count : {source_count, instance_count, name_count, fade_count})
        bound(count, maximum_count, "portable audio wire count exceeds its domain budget");
    std::optional<std::uint32_t> clock;
    if (flags & 2) clock = clock_bits;
    if (!fade_count && clock) invalid("empty portable audio fades cannot retain an epoch");
    Charge charge{limits.state.payload_bytes}; charge.add(32);
    std::array<SourceView, maximum_count> sources{};
    std::array<InstanceView, maximum_count> instances{};
    std::array<FadeGroup, maximum_count> groups{};
    const auto instance_reference = [&](std::uint64_t id) {
        for (std::size_t i = 0; i < instance_count; ++i) if (instances[i].id == id) return;
        invalid("portable audio binding refers to a missing instance");
    };
    const auto default_id = (flags & 1) ? reader.number(8) : 0;
    if ((flags & 1) && !default_id) invalid("portable audio default instance is zero");
    if (flags & 1) charge.add(8);
    const auto secondary_id = (flags & 4) ? reader.number(8) : 0;
    if ((flags & 4) && (!secondary_id || secondary_id == default_id))
        invalid("portable audio primary and secondary slots must be nonzero and distinct");
    if (flags & 4) charge.add(8);
    if (owned) {
        owned->version = static_cast<std::uint32_t>(version);
        owned->output_sample_rate = rate; owned->fade_clock = clock;
        if (flags & 1) owned->default_instance = default_id;
        if (flags & 4) owned->secondary_instance = secondary_id;
        owned->sources.reserve(static_cast<std::size_t>(source_count));
        owned->instances.reserve(static_cast<std::size_t>(instance_count));
        owned->fades.reserve(static_cast<std::size_t>(fade_count));
    }
    for (std::size_t i = 0; i < source_count; ++i) {
        const auto id = reader.number(8), kind = reader.number(1);
        if (!id || kind > 1 || reader.number(1)) invalid("invalid portable audio source ID/kind/reserved");
        for (std::size_t j = 0; j < i; ++j) if (sources[j].id == id) invalid("duplicate portable audio source ID");
        const auto channels = static_cast<std::uint16_t>(reader.number(2));
        const auto sample_rate = static_cast<std::uint32_t>(reader.number(4));
        const auto frames = reader.number(8);
        const auto key = reader.text(1024), encoded_identity = reader.text(40), pcm_identity = reader.take(40);
        const auto loop_start = version >= 4 ? reader.number(8) : 0;
        const bool has_continuation = version >= 4 && reader.boolean();
        std::string_view continuation_key, continuation_identity;
        if (has_continuation) {
            continuation_key = reader.text(1024); continuation_identity = reader.text(40);
            if (kind != 0 || continuation_key.empty() || continuation_key.find('\0') != continuation_key.npos
                || !loop_start) invalid("invalid portable audio continuation resource");
            digest(continuation_identity);
        }
        if (loop_start && loop_start >= frames) invalid("invalid portable audio loop boundary");
        digest(pcm_identity);
        if (sample_rate != rate || (channels != 1 && channels != 2)
            || frames > std::numeric_limits<std::size_t>::max() / channels)
            invalid("invalid portable audio PCM shape");
        if (kind == 0) {
            if (key.empty() || key.find('\0') != key.npos) invalid("invalid portable audio resource key");
            digest(encoded_identity);
        } else if (!key.empty() || !encoded_identity.empty()) invalid("intrinsic portable audio claims an encoded resource");
        charge.add(72 + key.size() + encoded_identity.size());
        if (version >= 4) charge.add(9);
        if (has_continuation) charge.add(8 + continuation_key.size() + continuation_identity.size());
        const auto samples = reader.number(8);
        if (kind == 0 && samples) invalid("resource portable audio cannot carry intrinsic PCM");
        if (kind == 1 && samples != frames * channels) invalid("portable audio intrinsic sample shape differs");
        bound(samples, std::numeric_limits<std::size_t>::max() / 2, "portable audio sample byte extent overflow");
        const auto pcm_bytes = static_cast<std::size_t>(samples) * 2;
        charge.add(pcm_bytes);
        const auto pcm = reader.take(pcm_bytes);
        if (kind == 1) check_pcm_digest(pcm, rate, channels, frames, pcm_identity);
        sources[i] = {id, frames, false};
        if (owned) {
            PortableAudioSource source;
            source.id = id; source.origin.kind = kind == 0 ? AudioSourceKind::resource : AudioSourceKind::intrinsic;
            source.origin.resource_key.assign(key); source.origin.encoded_sha1.assign(encoded_identity);
            if (has_continuation) source.origin.continuation = AudioResourceIdentity{
                std::string(continuation_key),std::string(continuation_identity)};
            source.loop_start_frame = loop_start;
            source.sample_rate = sample_rate; source.channels = channels; source.frames = frames;
            source.pcm_sha1.assign(pcm_identity); source.intrinsic_samples.reserve(static_cast<std::size_t>(samples));
            ValueReader samples_reader(pcm);
            for (std::size_t j = 0; j < samples; ++j)
                source.intrinsic_samples.push_back(signed_sample(static_cast<std::uint16_t>(samples_reader.number(2))));
            owned->sources.push_back(std::move(source));
        }
    }
    for (std::size_t i = 0; i < instance_count; ++i) {
        const auto id = reader.number(8); const bool has_track = reader.boolean();
        if (!id || reader.number(3)) invalid("invalid portable audio instance ID/reserved");
        for (std::size_t j = 0; j < i; ++j) if (instances[j].id == id) invalid("duplicate portable audio instance ID");
        instances[i] = {id, has_track, id == default_id}; charge.add(12);
        PortableAudioInstance instance{id, {}};
        if (has_track) {
            PortableAudioTrack track;
            track.source = reader.number(8); track.cursor = reader.number(8);
            track.playing = reader.boolean(); track.pending_eof = reader.boolean(); track.playback.loop = reader.boolean();
            const bool has_fade = reader.boolean();
            track.playback.gain = reader.integer(); track.playback.pan = reader.integer();
            track.playback.fade_in_ms = static_cast<std::uint32_t>(reader.number(4)); track.stop_attenuation = reader.integer();
            std::size_t source = 0;
            while (source < source_count && sources[source].id != track.source) ++source;
            if (source == source_count || track.cursor > sources[source].frames
                || (track.playback.loop && !sources[source].frames) || track.playback.fade_in_ms > INT32_MAX
                || track.stop_attenuation < 0 || track.stop_attenuation > 1000
                || (track.pending_eof && (track.playing || track.playback.loop || track.cursor != sources[source].frames)))
                invalid("invalid portable audio track/source/cursor/EOF state");
            sources[source].referenced = true; charge.add(44);
            if (has_fade) {
                PortableAudioPlayFade fade;
                fade.duration = static_cast<std::uint32_t>(reader.number(4));
                fade.start = static_cast<std::uint32_t>(reader.number(4)); fade.end = static_cast<std::uint32_t>(reader.number(4));
                const bool anchored = reader.boolean();
                if (reader.number(3)) invalid("nonzero portable audio play-ramp reserved field");
                const auto epoch = static_cast<std::uint32_t>(reader.number(4));
                if (!anchored && epoch) invalid("absent portable audio play clock must be zero");
                if (anchored) fade.clock = epoch;
                check_play_fade(fade, track.playback); track.play_fade = fade; charge.add(20);
            }
            if (version >= 2) {
                const bool has_start = reader.boolean();
                if (has_start) track.playback.start_time = static_cast<std::uint32_t>(reader.number(4));
                charge.add(has_start ? 5 : 1);
            }
            if (version >= 3) {
                track.default_manager = reader.boolean(); track.system_gain = reader.integer();
                instances[i].default_manager = *track.default_manager; charge.add(5);
            }
            if (owned) instance.track = std::move(track);
        }
        if (owned) owned->instances.push_back(std::move(instance));
    }
    for (std::size_t i = 0; i < source_count; ++i)
        if (!sources[i].referenced) invalid("portable audio has an unreferenced source");
    const auto slot_reference = [&](std::uint64_t id) {
        instance_reference(id);
        for (std::size_t i = 0; i < instance_count; ++i)
            if (instances[i].id == id && instances[i].has_track && !instances[i].default_manager)
                invalid("portable audio default slot belongs to another manager");
    };
    if (flags & 1) slot_reference(default_id);
    if (flags & 4) slot_reference(secondary_id);
    std::string_view previous; bool has_previous = false;
    for (std::size_t i = 0; i < name_count; ++i) {
        const auto key = reader.text(256); name(key);
        if (has_previous && !(previous < key)) invalid("duplicate/noncanonical portable audio name");
        previous = key; has_previous = true;
        const auto id = reader.number(8); instance_reference(id); charge.add(12 + key.size());
        if (owned) owned->names.emplace(std::string(key), id);
    }
    for (std::size_t i = 0; i < fade_count; ++i) {
        PortableAudioFade fade;
        fade.instance = reader.number(8); const auto parameter = reader.number(1), completion = reader.number(1);
        if (parameter > 2 || completion > 2 || reader.number(2)) invalid("unknown portable audio fade enum/reserved");
        fade.parameter = static_cast<AudioFadeParameter>(parameter); fade.completion = static_cast<AudioFadeCompletion>(completion);
        fade.from = reader.integer(); fade.to = reader.integer();
        fade.duration = static_cast<std::uint32_t>(reader.number(4)); fade.start = static_cast<std::uint32_t>(reader.number(4));
        fade.end = static_cast<std::uint32_t>(reader.number(4));
        if (version >= 3) {
            fade.id = reader.number(8); const auto phase = reader.number(1);
            if (fade.id != i + 1 || phase > 1 || reader.number(3))
                invalid("invalid portable audio registration ID/phase/reserved");
            fade.phase = static_cast<AudioFadePhase>(phase); fade.current = reader.integer();
        }
        instance_reference(fade.instance); check_fade(fade, clock, static_cast<std::uint32_t>(version));
        for (std::size_t j = 0; j < i; ++j)
            if (groups[j].instance == fade.instance && groups[j].parameter == fade.parameter)
                invalid("duplicate portable audio instance/group curve");
        groups[i] = {fade.instance, fade.parameter}; charge.add(version >= 3 ? 56 : 40);
        if (owned) owned->fades.push_back(fade);
    }
    if (reader.remaining()) invalid("trailing bytes in portable audio wire");
    return charge.total;
}
struct Writer {
    std::size_t limit, size = 0;
    std::string* output;
    void raw(std::string_view bytes) {
        if (bytes.size() > limit - size) throw std::length_error("portable audio wire budget exceeded");
        size += bytes.size(); if (output) output->append(bytes);
    }
    void number(std::uint64_t value, unsigned count) {
        char bytes[8]; for (unsigned i = 0; i < count; ++i) bytes[i] = static_cast<char>(value >> (8 * i));
        raw({bytes, count});
    }
    void text(std::string_view bytes) { number(bytes.size(), 4); raw(bytes); }
};
void write(Writer& w, const PortableAudioState& state, std::size_t body_bytes) {
    w.raw(magic); w.number(state.version, 4); w.number(state.version, 4); w.number(body_bytes, 8);
    w.number(state.output_sample_rate, 4); w.number(state.sources.size(), 4); w.number(state.instances.size(), 4);
    w.number(state.names.size(), 4); w.number(state.fades.size(), 4);
    w.number((state.default_instance ? 1 : 0) | (state.fade_clock ? 2 : 0)
        | (state.secondary_instance ? 4 : 0), 1); w.number(0, 3);
    w.number(state.fade_clock.value_or(0), 4); w.number(0, 4);
    if (state.default_instance) w.number(*state.default_instance, 8);
    if (state.secondary_instance) w.number(*state.secondary_instance, 8);
    for (const auto& source : state.sources) {
        w.number(source.id, 8); w.number(source.origin.kind == AudioSourceKind::resource ? 0 : 1, 1); w.number(0, 1);
        w.number(source.channels, 2); w.number(source.sample_rate, 4); w.number(source.frames, 8);
        w.text(source.origin.resource_key); w.text(source.origin.encoded_sha1); w.raw(source.pcm_sha1);
        if (state.version >= 4) {
            w.number(source.loop_start_frame, 8); w.number(source.origin.continuation ? 1 : 0, 1);
            if (source.origin.continuation) {
                w.text(source.origin.continuation->resource_key); w.text(source.origin.continuation->encoded_sha1);
            }
        }
        w.number(source.intrinsic_samples.size(), 8);
        for (const auto sample : source.intrinsic_samples) w.number(static_cast<std::uint16_t>(sample), 2);
    }
    for (const auto& instance : state.instances) {
        w.number(instance.id, 8); w.number(instance.track ? 1 : 0, 1); w.number(0, 3);
        if (!instance.track) continue;
        const auto& track = *instance.track;
        w.number(track.source, 8); w.number(track.cursor, 8); w.number(track.playing, 1); w.number(track.pending_eof, 1);
        w.number(track.playback.loop, 1); w.number(track.play_fade ? 1 : 0, 1);
        w.number(static_cast<std::uint32_t>(track.playback.gain), 4); w.number(static_cast<std::uint32_t>(track.playback.pan), 4);
        w.number(track.playback.fade_in_ms, 4); w.number(static_cast<std::uint32_t>(track.stop_attenuation), 4);
        if (track.play_fade) {
            const auto& fade = *track.play_fade;
            w.number(fade.duration, 4); w.number(fade.start, 4); w.number(fade.end, 4);
            w.number(fade.clock ? 1 : 0, 1); w.number(0, 3); w.number(fade.clock.value_or(0), 4);
        }
        if (state.version >= 2) {
            w.number(track.playback.start_time ? 1 : 0, 1);
            if (track.playback.start_time) w.number(*track.playback.start_time, 4);
        }
        if (state.version >= 3) {
            w.number(*track.default_manager, 1);
            w.number(static_cast<std::uint32_t>(track.system_gain), 4);
        }
    }
    for (const auto& binding : state.names) { w.text(binding.first); w.number(binding.second, 8); }
    for (const auto& fade : state.fades) {
        w.number(fade.instance, 8); w.number(static_cast<unsigned>(fade.parameter), 1);
        w.number(static_cast<unsigned>(fade.completion), 1); w.number(0, 2);
        w.number(static_cast<std::uint32_t>(fade.from), 4); w.number(static_cast<std::uint32_t>(fade.to), 4);
        w.number(fade.duration, 4); w.number(fade.start, 4); w.number(fade.end, 4);
        if (state.version >= 3) {
            w.number(fade.id, 8); w.number(static_cast<unsigned>(*fade.phase), 1); w.number(0, 3);
            w.number(static_cast<std::uint32_t>(*fade.current), 4);
        }
    }
}
}
std::string encode_portable_audio_state(const PortableAudioState& state, PortableAudioWireLimits limits) {
    check_limits(limits); const auto logical_bytes = portable_audio_payload_bytes(state, limits.state);
    Writer count{limits.wire_bytes, 0, nullptr}; write(count, state, 0);
    std::string bytes; bytes.reserve(count.size);
    Writer writer{limits.wire_bytes, 0, &bytes}; write(writer, state, count.size - header_bytes);
    if (parse(bytes, limits, nullptr) != logical_bytes) throw std::logic_error("portable audio producer/preflight accounting differs");
    return bytes;
}
PortableAudioState decode_portable_audio_state(std::string_view bytes, PortableAudioWireLimits limits) {
    check_limits(limits); bound(bytes.size(), limits.wire_bytes, "portable audio wire budget exceeded");
    if (bytes.size() < header_bytes) invalid("truncated portable audio header");
    const auto logical_bytes = parse(bytes, limits, nullptr);
    PortableAudioState state; parse(bytes, limits, &state);
    if (portable_audio_payload_bytes(state, limits.state) != logical_bytes)
        throw std::logic_error("portable audio preflight/DTO accounting differs");
    return state;
}
}
