// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/text_marker.hpp"
#include <stdexcept>

namespace selenis {
AtMarkerResult consume_at_marker_command(const ScriptTag& tag, TextLayers& text,
                                         const AtMarkerConsumers& consumers) {
    if (tag.name != "@") throw std::invalid_argument("expected native at-marker tag");
    // Retain this invocation's callbacks across synchronous owner effects.
    const auto active = consumers;
    if (!active.controls || !active.text_tweens || !active.publish_native_status_one)
        throw std::invalid_argument("at-marker requires actual owner consumers");
    const auto controls = active.controls();
    AtMarkerResult result;
    result.source = ordinary_skip_active(controls.skip) || controls.debug_skip_target != 0
        ? AtMarkerTweenSource::skip : AtMarkerTweenSource::selected_message;
    const auto specs = active.text_tweens(result.source);
    result.text = text.assign_tweens(specs, true);
    // The native status consumer's old14 gate follows genuine AssignTween.
    active.publish_native_status_one(tag);
    return result;
}
}
