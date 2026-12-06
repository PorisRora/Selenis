// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include "skip_commands.hpp"
#include "text_layers.hpp"
#include <cstdint>
#include <functional>
#include <vector>

namespace selenis {
enum class AtMarkerTweenSource { selected_message, skip };
struct AtMarkerControls {
    SkipCommandState skip;
    std::int32_t debug_skip_target = 0;
};
struct AtMarkerConsumers {
    std::function<AtMarkerControls()> controls;
    std::function<std::vector<TextAlphaTween>(AtMarkerTweenSource)> text_tweens;
    // Runtime's internal status1 consumer owns old14 suppression, actual
    // retained touch permission, every new1 wait-in (including old1), and the
    // live skip/autosave gate. A direct enum setter or edge notification cannot
    // replace it. The tag supplies only project SaveIntent source/line.
    std::function<void(const ScriptTag&)> publish_native_status_one;
};
struct AtMarkerResult {
    AtMarkerTweenSource source = AtMarkerTweenSource::selected_message;
    TextAssignResult text;
};

// Final expanded bounded tag; raw ingress/filters belong to the caller.
// The pinned native body does not parse fields or bypass. The actual selected
// TextLayers performs Ready and AssignTween(true): start at the old cursor,
// then consume through next_glyph_id. No new reason, timer, clear, FIFO, history,
// glyph, input or save producer is created by this text module. Serial owner
// use only. Callback exceptions retain earlier effects; no native C++ exception
// parity or unsupported view/status/inline-glyph support is implied.
AtMarkerResult consume_at_marker_command(const ScriptTag& tag, TextLayers& text,
                                         const AtMarkerConsumers& consumers);
}
