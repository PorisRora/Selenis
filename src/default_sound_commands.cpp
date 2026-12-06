// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/command_policy.hpp"
#include "selenis/default_sound_commands.hpp"
#include "selenis/conditional_commands.hpp"
#include <limits>
#include <stdexcept>

namespace selenis {
namespace {
void validate(const DefaultSoundControlRequest& request) {
    switch (request.kind) {
    case DefaultSoundControlKind::stop:
        if (request.value != 0) throw std::invalid_argument("default stop has no gain/pan value");
        break;
    case DefaultSoundControlKind::gain:
    case DefaultSoundControlKind::pan:
        break;
    default: throw std::invalid_argument("unknown default sound control kind");
    }
    if (request.duration_ms > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()))
        throw std::invalid_argument("default sound control time exceeds nonnegative int32 bounds");
}
}
DefaultSoundControlRequest default_sound_control_request(const ScriptTag& tag, bool native_fields) {
    (void)validate_tag(tag);
    DefaultSoundControlRequest request;
    if (builtin_command_route(tag.name) == "sstop") request.kind = DefaultSoundControlKind::stop;
    else if (tag.name == "sfade") request.kind = DefaultSoundControlKind::gain;
    else if (tag.name == "span") request.kind = DefaultSoundControlKind::pan;
    else throw std::invalid_argument("default sound control requires exact sstop/sfade/span");
    const auto value_field = request.kind == DefaultSoundControlKind::gain ? "gain" : "pan";
    for (const auto& field : tag.parameters) {
        if (field.first == "time") {
            const auto duration = conditional_atoi(field.second);
            if (duration < 0) throw std::invalid_argument("default sound controls require nonnegative time");
            request.duration_ms = static_cast<std::uint32_t>(duration);
        } else if (request.kind != DefaultSoundControlKind::stop && field.first == value_field) {
            request.value = conditional_atoi(field.second);
        } else if (!native_fields && !event_routing_field(tag, field.first)) {
            { if (!command_log_and_return) throw std::invalid_argument("unsupported default sound control field: " + field.first); }
        }
    }
    validate(request);
    return request;
}
void apply_default_sound_control(const DefaultSoundControlRequest& request,
                                 AudioService& audio, AudioFades& fades) {
    validate(request);
    const auto captured = audio.default_handle();
    if (!captured) return;
    if (request.kind == DefaultSoundControlKind::stop) {
        if (request.duration_ms) {
            audio.schedule_timed_stop(fades, *captured, request.duration_ms);
        } else {
            fades.cancel(*captured);
            audio.retire(*captured);
        }
        return;
    }
    if (!audio.contains(*captured)) return;
    const auto parameter = request.kind == DefaultSoundControlKind::gain
        ? AudioFadeParameter::gain : AudioFadeParameter::pan;
    if (request.duration_ms) {
        const auto current = audio.info(*captured);
        fades.schedule(*captured, parameter,
                       request.kind == DefaultSoundControlKind::gain ? current.gain : current.pan,
                       request.value, request.duration_ms);
    } else {
        fades.cancel(*captured, parameter);
        if (request.kind == DefaultSoundControlKind::gain) audio.set_gain(*captured, request.value);
        else audio.set_pan(*captured, request.value);
    }
}
}
