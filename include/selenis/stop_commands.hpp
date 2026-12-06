// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "autosave_commands.hpp"
#include "input.hpp"
#include "owned_text.hpp"
#include "skip_commands.hpp"
#include <cstdint>
#include <functional>
#include <vector>

namespace selenis {
enum class StopTweenSource { selected_message, skip };

struct StopControlState {
    SkipCommandState skip;
    std::int32_t debug_skip_target = 0;
    AutosavePolicy autosave;
    bool stop_by_stop = true;
};

struct StopCommandConsumers {
    // Live owner state, read separately at the text/save/automode boundaries.
    std::function<StopControlState()> controls;
    std::function<std::int32_t()> status;
    std::function<std::vector<TextAlphaTween>(StopTweenSource)> text_tweens;
    // Internal current/previous status publication and scheduler admission.
    // No hold/save/wait-out dispatch here; orchestration below owns those.
    std::function<void(std::int32_t)> publish_status;
    // Required only when the actual old14/skip gates admit the Save call.
    SaveIntentCallback save;
    // Required only at the actual stop_by_stop gate. Calls internal
    // set_automode_mode(false,false) + protected publication.
    std::function<void()> disable_automode;
    // Optional enclosing layout owner, using this same timeline and cursor.
    std::function<TextAssignResult(const std::vector<TextAlphaTween>&)> assign_text = {};
};

struct StopCommandResult {
    StopTweenSource tween_source = StopTweenSource::selected_message;
    TextAssignResult text;
    bool status_published = false;
    bool save_dispatched = false;
    bool automode_disable_requested = false;
};

// Final expanded stop tag; parameters are deliberately ignored. Raw ingress
// bounds belong to the caller. No new timer, text wait or confirmation wait.
// Callback exceptions retain earlier effects; no native exception-parity claim.
StopCommandResult consume_stop_command(const ScriptTag& tag,
    OwnedTextTimeline& text, InputController& input,
    const StopCommandConsumers& consumers);

enum class StopWaitResult {
    not_stopped, pending, timer, text_tween, text_clear_tween, sound, video
};

struct StopWaitContext {
    std::int32_t status = 0;
    std::uint32_t now = 0;
    std::uint32_t deadline = 0;
    bool automode_active = false;
    bool debug_skip_active = false;
    bool text_tween = false;
    bool text_clear_tween = false;
    bool sound = false;
    bool video = false;
};

struct StopWaitConsumers {
    // Actual configured synchronization voices, only queried for expired
    // timer with automode still active. Missing consumers are explicit errors.
    std::function<bool()> automode_timer_ready;
    std::function<bool()> text_clear_tween_finished;
    // Query captured/owned objects, never silently substitute the latest voice.
    std::function<std::int32_t()> sound_playing;
    std::function<bool()> video_playing;
    // Required only for actual completion: internal status0, existing
    // reason/deadline cleanup and GlyphOff.
    std::function<void()> release_status;
};

// Ordered existing reason consumers; deliberately no confirmation parameter.
// No reason stays pending even if the assigned Stop text has finished.
// An active debug stop belongs to Execute before ordinary wait reasons. Serial owner use only.
StopWaitResult consume_stop_wait(const StopWaitContext& context,
    const OwnedTextTimeline& text, const StopWaitConsumers& consumers);
}
