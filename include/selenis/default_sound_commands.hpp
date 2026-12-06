// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "audio.hpp"
#include "audio_fades.hpp"
#include "commands.hpp"
#include <cstdint>

namespace selenis {
enum class DefaultSoundControlKind { stop, gain, pan };
struct DefaultSoundControlRequest {
    DefaultSoundControlKind kind = DefaultSoundControlKind::stop;
    std::int32_t value = 0;
    std::uint32_t duration_ms = 0;
};

// Exact expanded/filtered sstop, sfade and span. Default primary manager slot,
// no public SE id. Decimal-prefix value/time parsing uses existing project bounds.
DefaultSoundControlRequest default_sound_control_request(const ScriptTag& expanded_tag, bool native_fields = false);

// Serial owner phase; actual existing PCM service and curves, no new player/clock.
// The Runtime owner cancels captured finish callbacks before immediate stop.
// Immediate stop retires the object; timed stop uses the existing hidden group
// and retains its stopped object. Curves capture handles, never replacement names.
// No mutable state is retained here; reset/destruction belongs to audio/fade owners.
void apply_default_sound_control(const DefaultSoundControlRequest& request,
                                 AudioService& audio, AudioFades& fades);
}
