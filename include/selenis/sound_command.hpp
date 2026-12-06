// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "audio.hpp"
#include "commands.hpp"
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace selenis {
enum class SoundPlayTarget { default_sound, named_se };
struct SoundPlayRequest {
    SoundPlayTarget target = SoundPlayTarget::default_sound;
    // Default sound has no public SE id; its handle belongs to the Runtime owner.
    std::string id;
    std::string file;
    AudioPlaybackOptions playback;
    // Every signed int32 uses real bounded eager decoding. The pinned concrete
    // native track also does not use this integer to choose a storage policy.
    std::int32_t buffer_hint = 0;
    // sxfade retains the captured previous default primary as a secondary PCM
    // owner. Ordinary splay replaces both default slots before resource IO.
    bool crossfade = false;
    // SE only: present atoi-nonzero can suppress replay while ordinary skip is
    // allowed and active. This is distinct from loop's exact-string boolean.
    bool skippable = false;
    bool native_fields = false;
};

// Exact splay/sxfade/seplay after common ingress, expansion and filtering. Does not
// rescan dollar expressions. Parsed time=0..INT32_MAX selects hidden fade-in.
// Splay absent loop=true; seplay absent loop=false; present exact "0" is false.
SoundPlayRequest sound_play_request(const ScriptTag& expanded_tag, bool native_fields = false,
                                   bool allow_empty_file = false);
// BuildTextLayer captures an exact voice Block; PlayVoice forwards its complete
// fields to CommandSeplay with internal save=true. Adapt only an owned copy's
// command name; never change the retained voice record or invent fields.
// Runtime separately suppresses ordinary saved-SE retention on that route.
SoundPlayRequest backlog_voice_request(const ScriptTag& captured_voice, bool allow_empty_file = false);

// Owned SE descriptions for ordinary dispatch, including CommandVoice's exact
// voice source after existing typed sound validation. Retain the source name,
// fields and provenance; execution uses a separate seplay copy. Blank non-loop
// entries remain distinct from absent ids. Not native save wire or playback restore.
class SavedSeCommands {
    struct Entry { ScriptTag tag; std::size_t bytes; };
    using Entries = std::map<std::string, Entry, std::less<>>;
public:
    SavedSeCommands() = default;
    SavedSeCommands(const SavedSeCommands&) = delete;
    SavedSeCommands& operator=(const SavedSeCommands&) = delete;
    SavedSeCommands(SavedSeCommands&&) = delete;
    SavedSeCommands& operator=(SavedSeCommands&&) = delete;
    class Prepared {
        friend class SavedSeCommands;
        Entries::node_type entry_;
        const SavedSeCommands* owner_ = nullptr;
        std::uint64_t revision_ = 0;
        std::size_t replaced_bytes_ = 0;
    };
    Prepared prepare(std::string_view id, const ScriptTag& expanded_tag, bool loop) const;
    // Serial owner publication; false rejects a foreign/stale candidate before
    // any change. A valid node is published without allocating another map key.
    bool commit(Prepared&& prepared) noexcept;
    void retain(std::string_view id, const ScriptTag& expanded_tag, bool loop);
    void erase(std::string_view id);
    std::optional<ScriptTag> get(std::string_view id) const;
    using Snapshot = std::map<std::string, ScriptTag, std::less<>>;
    Snapshot snapshot() const;
    void restore_snapshot(const Snapshot&);
    void swap(SavedSeCommands& other);
    std::size_t size() const noexcept { return entries_.size(); }
    std::size_t byte_count() const noexcept { return bytes_; }
private:
    Entries entries_;
    std::size_t bytes_ = 0;
    std::uint64_t revision_ = 0;
};

// Owned PCM consumer; no resource IO, slot map, retirement, callback or device.
// The owner retires captured old handles before IO, then publishes this result.
// The Runtime selects both-slot replacement or the crossfade handoff before IO.
PcmSound decode_sound_play(const SoundPlayRequest& request, std::string_view encoded,
                          AudioDecodeLimits limits = {});
// Runtime should use this overload with its actual output rate before play.
PcmSound decode_sound_play(const SoundPlayRequest& request, std::string_view encoded,
                          std::uint32_t output_sample_rate, AudioDecodeLimits limits = {});
}
