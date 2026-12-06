// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/stop_commands.hpp"
#include <stdexcept>
#include <string>

namespace selenis {
namespace {
template<class Callback>
void require(const Callback& callback, const char* name) {
    if (!callback)
        throw std::invalid_argument(std::string("stop requires an actual ") + name + " consumer");
}

bool skipped(const StopControlState& state) noexcept {
    return ordinary_skip_active(state.skip) || state.debug_skip_target != 0;
}

void check_tag(const ScriptTag& tag) {
    if (tag.name != "stop") throw std::invalid_argument("expected native stop tag");
    if (tag.source.size() > maximum_save_source_bytes || tag.source.find('\0') != tag.source.npos
        || tag.line < -1 || tag.loader_lua_complete)
        throw std::invalid_argument("invalid stop project source/line/loader metadata");
}
}

StopCommandResult consume_stop_command(const ScriptTag& tag, OwnedTextTimeline& text,
    InputController& input, const StopCommandConsumers& consumers) {
    check_tag(tag);
    // Own this invocation's callbacks across save/event side effects.
    const auto active = consumers;
    require(active.controls, "control-state");
    require(active.status, "script-status");
    require(active.text_tweens, "text-configuration");

    StopCommandResult result;
    result.tween_source = skipped(active.controls()) ? StopTweenSource::skip
                                                    : StopTweenSource::selected_message;
    const auto specs = active.text_tweens(result.tween_source);
    result.text = active.assign_text ? active.assign_text(specs) : text.assign_tweens(specs, true);
    if (active.status() != 14) {
        require(active.publish_status, "internal status publication");
        active.publish_status(3);
        result.status_published = true;
        input.set_use_touch_hold(false);
        const auto state = active.controls();
        if (!skipped(state)) {
            require(active.save, "SaveIntent");
            dispatch_save_intent(resolve_save_intent(state.autosave,
                SaveTrigger::story_status, tag), active.save);
            result.save_dispatched = true;
        }
    }
    // Native reads this gate after SetStatus/Save, including the old14 path.
    if (active.controls().stop_by_stop) {
        require(active.disable_automode, "internal automode-off");
        active.disable_automode();
        result.automode_disable_requested = true;
    }
    return result;
}

StopWaitResult consume_stop_wait(const StopWaitContext& context,
    const OwnedTextTimeline& text, const StopWaitConsumers& consumers) {
    if (context.status != 3) return StopWaitResult::not_stopped;
    if (context.debug_skip_active)
        return StopWaitResult::pending; // Execute owns target reconstruction before ordinary wait reasons.
    const auto active = consumers;
    const auto release = [&](StopWaitResult reason) {
        require(active.release_status, "internal wait release");
        active.release_status();
        return reason;
    };

    if (context.deadline != 0 && context.now > context.deadline) {
        if (!context.automode_active) return release(StopWaitResult::timer);
        require(active.automode_timer_ready, "automode synchronization");
        if (active.automode_timer_ready()) return release(StopWaitResult::timer);
    }
    if (context.text_tween)
        return text.was_tween_finished() ? release(StopWaitResult::text_tween)
                                         : StopWaitResult::pending;
    if (context.text_clear_tween) {
        require(active.text_clear_tween_finished, "text-clear completion");
        return active.text_clear_tween_finished() ? release(StopWaitResult::text_clear_tween)
                                                 : StopWaitResult::pending;
    }
    if (context.sound) {
        require(active.sound_playing, "captured sound query");
        return active.sound_playing() == 0 ? release(StopWaitResult::sound)
                                          : StopWaitResult::pending;
    }
    if (context.video) {
        require(active.video_playing, "owned video query");
        return active.video_playing() ? StopWaitResult::pending : release(StopWaitResult::video);
    }
    return StopWaitResult::pending;
}
}
