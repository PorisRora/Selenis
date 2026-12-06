// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/sound_command.hpp"
#include "selenis/command_policy.hpp"
#include "selenis/audio_vorbis.hpp"
#include "selenis/audio_wave_formats.hpp"
#include "selenis/conditional_commands.hpp"
#include <limits>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
void validate_request(const SoundPlayRequest& request, bool allow_empty_file = false) {
    if (request.target == SoundPlayTarget::default_sound) {
        if (!request.id.empty())
            throw std::invalid_argument("default sound does not select a public SE id");
    } else if (request.target == SoundPlayTarget::named_se) {
        if (request.crossfade)
            throw std::invalid_argument("crossfade requires the default sound manager");
        if ((!request.native_fields && request.id.empty()) || request.id.size() > 256)
            throw std::invalid_argument("named SE requires 1..256 printable ASCII id bytes");
        for (unsigned char byte : request.id)
            if (byte < 0x20 || byte > 0x7e)
                throw std::invalid_argument("named SE requires a printable ASCII id");
    } else {
        throw std::invalid_argument("unknown sound play target");
    }
    if ((!request.native_fields && !allow_empty_file && request.file.empty()) || request.file.size() > 1024
        || request.file.find('\0') != request.file.npos)
        throw std::invalid_argument("sound play requires a nonempty NUL-free resource path of at most 1024 bytes");
    if (request.playback.fade_in_ms > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()))
        throw std::invalid_argument("sound play fade-in requires a nonnegative int32 duration");
}
}

SoundPlayRequest sound_play_request(const ScriptTag& tag, bool native_fields, bool allow_empty_file) {
    const auto route = builtin_command_route(tag.name);
    if (route != "splay" && route != "sxfade" && route != "seplay")
        throw std::invalid_argument("sound play supports exact splay/sxfade/seplay commands only");
    if (tag.loader_lua_complete
        || (tag.event_handler_command && (!tag.source.empty() || tag.line != 0)))
        throw std::invalid_argument("invalid sound command metadata");
    SoundPlayRequest request;
    request.native_fields = native_fields;
    request.target = route == "seplay" ? SoundPlayTarget::named_se : SoundPlayTarget::default_sound;
    request.crossfade = route == "sxfade";
    request.playback.loop = request.target == SoundPlayTarget::default_sound;
    for (const auto& field : tag.parameters) {
        if (field.second.size() > 16 * 1024)
            throw std::length_error("expanded sound value exceeds 16 KiB");
        if (field.first == "file") request.file = field.second;
        else if (field.first == "id" && request.target == SoundPlayTarget::named_se) request.id = field.second;
        else if (field.first == "loop") request.playback.loop = field.second != "0";
        else if (field.first == "gain") request.playback.gain = conditional_atoi(field.second);
        else if (field.first == "pan") request.playback.pan = conditional_atoi(field.second);
        else if (field.first == "buffer") request.buffer_hint = conditional_atoi(field.second);
        else if (field.first == "skippable" && request.target == SoundPlayTarget::named_se)
            request.skippable = conditional_atoi(field.second) != 0;
        else if (field.first == "time") {
            const auto duration = conditional_atoi(field.second);
            if (duration < 0)
                throw std::invalid_argument("sound play fade-in requires a nonnegative int32 duration");
            request.playback.fade_in_ms = static_cast<std::uint32_t>(duration);
        } else if (!native_fields && !event_routing_field(tag, field.first)) {
            throw std::invalid_argument("unsupported sound play field");
        }
    }
    validate_request(request, allow_empty_file);
    return request;
}

SoundPlayRequest backlog_voice_request(const ScriptTag& captured_voice, bool allow_empty_file) {
    if (captured_voice.name != "voice")
        throw std::invalid_argument("backlog voice requires a captured complete voice command");
    auto playable = captured_voice;
    playable.name = "seplay";
    return sound_play_request(playable, command_log_and_return, allow_empty_file);
}

SavedSeCommands::Prepared SavedSeCommands::prepare(std::string_view id, const ScriptTag& tag, bool loop) const {
    if (id.size() > 256)
        throw std::invalid_argument("saved SE requires 1..256 printable ASCII id bytes");
    for (const unsigned char byte : id)
        if (byte < 0x20 || byte > 0x7e)
            throw std::invalid_argument("saved SE requires a printable ASCII id");
    if (tag.name == "voice") {
        // CommandVoice's ordinary route executes an owned seplay copy, but its
        // retained source remains the complete voice block. This validates the
        // existing typed payload without playing or rewriting that source.
        (void)backlog_voice_request(tag);
    } else if (builtin_command_route(tag.name) != "seplay") {
        throw std::invalid_argument("saved SE requires an expanded seplay or voice command");
    }
    const auto payload = validate_tag(tag);
    ScriptTag next;
    next.line = 0;
    if (loop) next = tag;
    const auto bytes = id.size() + (loop ? payload : 0);
    const auto found = entries_.find(id);
    const auto retained = bytes_ - (found == entries_.end() ? 0 : found->second.bytes);
    if ((found == entries_.end() && entries_.size() == CommandQueue::maximum_pending)
        || bytes > CommandQueue::maximum_bytes - retained)
        throw std::length_error("saved SE command budget exceeded");
    if (revision_ == std::numeric_limits<std::uint64_t>::max())
        throw std::length_error("saved SE command revision exhausted");
    Entries staging;
    staging.emplace(std::string(id), Entry{std::move(next), bytes});
    Prepared prepared;
    prepared.entry_ = staging.extract(staging.begin());
    prepared.owner_ = this;
    prepared.revision_ = revision_;
    prepared.replaced_bytes_ = found == entries_.end() ? 0 : found->second.bytes;
    return prepared;
}

bool SavedSeCommands::commit(Prepared&& prepared) noexcept {
    if (prepared.owner_ != this || prepared.revision_ != revision_ || prepared.entry_.empty()) return false;
    const auto bytes = prepared.entry_.mapped().bytes;
    const auto found = entries_.find(prepared.entry_.key());
    if (found == entries_.end()) {
        if (!entries_.insert(std::move(prepared.entry_)).inserted) return false;
    } else {
        using std::swap;
        swap(found->second, prepared.entry_.mapped());
    }
    bytes_ = bytes_ - prepared.replaced_bytes_ + bytes;
    ++revision_;
    prepared.owner_ = nullptr;
    return true;
}

void SavedSeCommands::retain(std::string_view id, const ScriptTag& tag, bool loop) {
    auto prepared = prepare(id, tag, loop);
    if (!commit(std::move(prepared))) throw std::logic_error("saved SE candidate unexpectedly stale");
}

void SavedSeCommands::erase(std::string_view id) {
    const auto found = entries_.find(id);
    if (found == entries_.end()) return;
    if (revision_ == std::numeric_limits<std::uint64_t>::max())
        throw std::length_error("saved SE command revision exhausted");
    bytes_ -= found->second.bytes;
    entries_.erase(found);
    ++revision_;
}

std::optional<ScriptTag> SavedSeCommands::get(std::string_view id) const {
    const auto found = entries_.find(id);
    return found == entries_.end() ? std::nullopt : std::optional<ScriptTag>(found->second.tag);
}
SavedSeCommands::Snapshot SavedSeCommands::snapshot() const {
    Snapshot result;
    for (const auto& entry : entries_) result.emplace(entry.first,entry.second.tag);
    return result;
}
void SavedSeCommands::restore_snapshot(const Snapshot& snapshot) {
    if(revision_==UINT64_MAX)throw std::length_error("saved SE revision exhausted");
    SavedSeCommands candidate;
    for(const auto& entry:snapshot) {
        if(entry.second.name.empty()) {
            if(!entry.second.parameters.empty() || !entry.second.source.empty() || entry.second.line!=0)
                throw std::invalid_argument("malformed blank saved SE entry");
            candidate.retain(entry.first,{"seplay",{{"id",entry.first},{"file",""}},{},0},false);
        } else candidate.retain(entry.first,entry.second,true);
    }
    entries_.swap(candidate.entries_);bytes_=candidate.bytes_;++revision_;
}

void SavedSeCommands::swap(SavedSeCommands& other) {
    if (revision_ == UINT64_MAX || other.revision_ == UINT64_MAX)
        throw std::length_error("saved SE revision exhausted");
    entries_.swap(other.entries_);
    std::swap(bytes_, other.bytes_);
    ++revision_;
    ++other.revision_;
}

PcmSound decode_sound_play(const SoundPlayRequest& request, std::string_view encoded,
                          AudioDecodeLimits limits) {
    validate_request(request);
    auto sound = encoded.substr(0, 4) == "OggS"
        ? decode_ogg_vorbis_pcm16(encoded, limits)
        : decode_wave_pcm16_supported_formats(encoded, limits);
    if (request.playback.loop && sound.samples.empty())
        throw std::invalid_argument("empty sound cannot make loop progress");
    return sound;
}

PcmSound decode_sound_play(const SoundPlayRequest& request, std::string_view encoded,
                          std::uint32_t output_sample_rate, AudioDecodeLimits limits) {
    return convert_pcm16_for_output(decode_sound_play(request, encoded, limits),
                                   output_sample_rate, limits);
}
}
