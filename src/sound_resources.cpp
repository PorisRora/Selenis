// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/sound_resources.hpp"
#include "selenis/sound_command.hpp"
#include "audio_encoded_digest.hpp"
#include <algorithm>
#include <array>
#include <exception>
#include <optional>
#include <limits>
#include <stdexcept>

namespace selenis {
namespace {
enum class SoundLookup { suffixes, exact_vorbis };
struct DecodedSound {
    ResolvedSoundResource value;
    bool vorbis;
};
std::optional<DecodedSound> read_sound_resource(const Resources& resources,
    std::string_view resolved_key, std::uint32_t output_sample_rate, bool loop,
    AudioDecodeLimits limits, AudioPreparationBudget preparation, SoundLookup lookup,
    SoundResourceStorage storage) {
    if (!output_sample_rate || output_sample_rate > 192000)
        throw std::invalid_argument("sound output rate must be in 1..192000");
    if (!limits.maximum_encoded_bytes || !limits.maximum_frames || !limits.maximum_pcm_bytes
        || !limits.maximum_decoder_bytes || !limits.maximum_conversion_bytes)
        throw std::invalid_argument("sound resource decode limits must be positive");
    if (!preparation.maximum_bytes)
        throw std::invalid_argument("sound preparation budget must be positive");
    if (preparation.resident_pcm_bytes >= preparation.maximum_bytes)
        throw std::length_error("sound resident PCM exhausts the preparation budget");
    const auto available = preparation.maximum_bytes - preparation.resident_pcm_bytes;
    if (available <= 1)
        throw std::length_error("sound encoded input lacks preparation capacity");
    const auto key = resource_key(resolved_key);
    const auto encoded_limit = std::min({limits.maximum_encoded_bytes,
        AudioDecodeLimits{}.maximum_encoded_bytes, available - 1});
    ResourceStreamLimits stream_limits;
    stream_limits.max_file_bytes = encoded_limit;
    stream_limits.max_buffer_bytes = encoded_limit;
    stream_limits.max_read_bytes = 64 * 1024;
    SoundPlayRequest request;
    request.file = key;
    request.playback.loop = loop;
    constexpr std::array<std::string_view, 5> suffixes{"", ".ogg", ".OGG", ".wav", ".WAV"};
    std::exception_ptr first_rejection;
    for (std::size_t index = 0; index != (lookup == SoundLookup::suffixes ? suffixes.size() : 1); ++index) {
        const auto suffix = suffixes[index];
        if (suffix.size() > 1024 - key.size())
            throw std::length_error("sound suffix exceeds the resource path budget");
        auto candidate = key + std::string(suffix);
        auto stream = resources.open(candidate, stream_limits);
        if (!stream) continue;
        // Also constrain custom open implementations that retain a larger
        // extent; never allocate their encoded input before this check.
        if (stream->size() > encoded_limit)
            throw std::length_error("sound encoded extent exceeds the byte budget");
        std::string encoded(static_cast<std::size_t>(stream->size()), '\0');
        if (encoded.capacity() >= available)
            throw std::length_error("sound encoded capacity exceeds the preparation budget");
        const auto pcm_available = available - encoded.capacity() - 1;
        for (std::size_t offset = 0; offset != encoded.size();) {
            const auto count = std::min({encoded.size() - offset,
                stream_limits.max_read_bytes, stream->max_read_bytes()});
            const auto received = stream->read_at(offset, encoded.data() + offset, count);
            if (received != count)
                throw std::runtime_error("sound resource stream ended before its owned extent");
            offset += received;
        }
        std::shared_ptr<AudioEncodedDigest> identity;
        const bool playback = storage == SoundResourceStorage::playback;
        const auto immutable = playback ? resources.immutable_identity(candidate) : std::nullopt;
        if (playback) {
            identity = immutable
                ? std::make_shared<AudioEncodedDigest>(std::move(stream), immutable->owner)
                : std::make_shared<AudioEncodedDigest>();
        }
        // Materializing adapters without an immutable owner must release their
        // stream before decoding. The one owned copy may live with the PCM.
        stream.reset();
        const bool vorbis = encoded.compare(0, 4, "OggS") == 0;
        const auto workspace = vorbis ? limits.maximum_decoder_bytes : 0;
        if (workspace >= pcm_available || pcm_available - workspace < sizeof(std::int16_t))
            throw std::length_error("sound decoder/PCM preparation budget exceeded");
        auto decode_limits = limits;
        decode_limits.maximum_pcm_bytes = std::min(limits.maximum_pcm_bytes, pcm_available - workspace);
        PcmSound pcm;
        try {
            if (lookup == SoundLookup::exact_vorbis && !vorbis)
                throw std::invalid_argument("Vorbis continuation requires a Vorbis stream");
            if (playback && vorbis) {
                const auto ext = candidate.rfind('.');
                const bool paired = ext != candidate.npos && ext >= 2 && candidate.compare(ext - 2, 2, "_a") == 0;
                if (detail::prepare_vorbis_playback(encoded, loop || paired || lookup == SoundLookup::exact_vorbis,
                                                   output_sample_rate, decode_limits, pcm, identity))
                    return DecodedSound{{std::move(pcm),
                        {AudioSourceKind::resource, std::move(candidate), {}, {}, std::move(identity)}}, true};
            }
            pcm = decode_sound_play(request, encoded, decode_limits);
        } catch (const std::invalid_argument&) {
            if (!first_rejection) first_rejection = std::current_exception();
            continue;
        }
        // The decoder has released its workspace. Conversion must still charge
        // both its input and output vectors while encoded bytes remain alive.
        auto conversion_limits = limits;
        conversion_limits.maximum_pcm_bytes = std::min(limits.maximum_pcm_bytes, pcm_available);
        conversion_limits.maximum_conversion_bytes = std::min(limits.maximum_conversion_bytes, pcm_available);
        pcm = convert_pcm16_for_output(std::move(pcm), output_sample_rate, conversion_limits);
        if (!playback) {
            auto source = resource_audio_source(candidate, encoded);
            return DecodedSound{{std::move(pcm), std::move(source)}, vorbis};
        }
        if (!immutable) {
            pcm.encoded_source = std::make_shared<const std::string>(std::move(encoded));
            identity->remember(pcm.encoded_source);
        }
        return DecodedSound{{std::move(pcm),
            {AudioSourceKind::resource, std::move(candidate), {}, {}, std::move(identity)}}, vorbis};
    }
    if (first_rejection) {
        try { std::rethrow_exception(first_rejection); }
        catch (const std::invalid_argument& error) { throw SoundResourceDecodeError(error.what()); }
    }
    return std::nullopt;
}
}
ResolvedSoundResource resolve_sound_resource(const Resources& resources,
    std::string_view resolved_key, std::uint32_t output_sample_rate, bool loop,
    AudioDecodeLimits limits, AudioPreparationBudget preparation,
    SoundResourceContinuation continuation, SoundResourceStorage storage) {
    if (continuation != SoundResourceContinuation::discover
        && continuation != SoundResourceContinuation::single_file)
        throw std::invalid_argument("unknown sound continuation lookup policy");
    auto primary = read_sound_resource(resources,resolved_key,output_sample_rate,loop,
        limits,preparation,SoundLookup::suffixes,storage);
    if (!primary) throw SoundResourceNotFoundError("sound resource was not found");
    auto& value = primary->value;
    if (!primary->vorbis || continuation == SoundResourceContinuation::single_file) return std::move(value);
    const auto& key = value.source.resource_key;
    const auto extension = key.rfind('.');
    const auto separator = key.rfind('/');
    if (extension == key.npos || extension < 2 || (separator != key.npos && extension < separator)
        || key.compare(extension - 2, 2, "_a") != 0) return std::move(value);
    const auto companion = key.substr(0,extension - 2) + "_b" + key.substr(extension);
    const auto primary_bytes = value.pcm.storage().total();
    if (primary_bytes > preparation.maximum_bytes - preparation.resident_pcm_bytes)
        throw std::length_error("sound continuation primary exceeds preparation capacity");
    auto secondary_preparation = preparation;
    secondary_preparation.resident_pcm_bytes += primary_bytes;
    std::optional<DecodedSound> secondary;
    try {
        secondary = read_sound_resource(resources,companion,output_sample_rate,false,
            limits,secondary_preparation,SoundLookup::exact_vorbis,storage);
    } catch (const std::invalid_argument&) {
        // Native Vorbis Load retains its valid primary when the optional
        // companion fails to decode. IO/allocation/budget errors stay explicit.
        return std::move(value);
    }
    if (!secondary) return std::move(value);
    auto& tail = secondary->value;
    const auto first_frames = value.pcm.frames(), tail_frames = tail.pcm.frames();
    if (!tail_frames || first_frames > limits.maximum_frames
        || tail_frames > limits.maximum_frames - first_frames)
        throw std::length_error("sound continuation frame budget exceeded");
    if (value.pcm.windowed) {
        value.pcm=join_vorbis_playback(std::move(value.pcm),std::move(tail.pcm));
        value.source.continuation = AudioResourceIdentity{
            std::move(tail.source.resource_key), std::move(tail.source.encoded_sha1), std::move(tail.source.pending_sha1)};
        return std::move(value);
    }
    const auto channels=std::max(value.pcm.channels,tail.pcm.channels);
    if (first_frames+tail_frames>SIZE_MAX/channels) throw std::length_error("sound continuation sample count overflow");
    const auto samples = (first_frames+tail_frames)*channels;
    if (samples > limits.maximum_pcm_bytes / sizeof(std::int16_t)
        || samples > value.pcm.samples.max_size())
        throw std::length_error("sound continuation PCM storage budget exceeded");
    const auto retained = primary_bytes + tail.pcm.samples.capacity() * sizeof(std::int16_t);
    const auto available = preparation.maximum_bytes - preparation.resident_pcm_bytes;
    if (retained > available || samples > (available - retained) / sizeof(std::int16_t))
        throw std::length_error("sound continuation join preparation budget exceeded");
    std::vector<std::int16_t> joined;
    joined.reserve(samples);
    if (joined.capacity() > (available - retained) / sizeof(std::int16_t))
        throw std::length_error("sound continuation allocated capacity exceeds preparation budget");
    for (const auto* part:{&value.pcm,&tail.pcm}) {
        if (part->channels==channels) joined.insert(joined.end(),part->samples.begin(),part->samples.end());
        else for (auto mono:part->samples) {joined.push_back(mono);joined.push_back(mono);}
    }
    value.pcm.samples=std::move(joined);value.pcm.channels=channels;
    value.pcm.loop_start_frame = first_frames;
    value.source.continuation = AudioResourceIdentity{tail.source.resource_key,tail.source.encoded_sha1};
    return std::move(value);
}
}
