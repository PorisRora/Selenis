// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "stop_commands.hpp"
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace selenis {
struct WaitSoundTarget {
    std::string name;
    // Stable token for the resolved channel, not a lookup of the latest voice.
    // Zero is a valid channel token. This is not a native object address.
    std::uint64_t channel = 0;
};

// Owned per caret. Copy together with suspended callers; successful Jump uses
// a fresh instance. A deadline is independent of the getter's time flag.
struct WaitReasons {
    std::uint32_t deadline = 0;
    bool time = false;
    bool text_tween = false;
    bool text_clear_tween = false;
    bool sound = false;
    bool video = false;
    WaitSoundTarget sound_target;
    std::string video_name;
};

// Internal status0 cleanup only; retained names/channel remain inactive.
// Silent Lua status writes must not call this helper.
void clear_wait_reasons(WaitReasons& reasons) noexcept;

struct WaitCommandContext {
    std::uint32_t now = 0;
    SkipCommandState skip;
    std::int32_t debug_skip_target = 0;
};

struct WaitCommandConsumers {
    // Queried at publication, after actual reason/text effects. Old14 guards
    // SetStatus but does not suppress those producer effects.
    std::function<std::int32_t()> status;
    std::function<void(std::int32_t)> publish_status;
    std::function<std::vector<TextAlphaTween>(StopTweenSource)> text_tweens;
    std::function<std::optional<std::uint64_t>(std::string_view)> resolve_sound;
    // Actual GetStartTime. Missing live sound or zero start returns early.
    std::function<std::optional<std::uint32_t>(const WaitSoundTarget&)> sound_start_time;
    std::function<TextAssignResult(const std::vector<TextAlphaTween>&)> assign_text = {};
};

enum class WaitBranch {
    bypassed, unknown_sound, no_sound_start, time, sound_time,
    sound, video, text_tween, text_clear_tween
};
struct WaitCommandResult {
    WaitBranch branch = WaitBranch::bypassed;
    std::int32_t requested_status = 4;
    bool status_published = false;
    std::optional<StopTweenSource> tween_source;
    std::optional<TextAssignResult> text;
};

// Final expanded bounded tag. Presence precedence: se, video, scenario, time.
// Only reached numeric fields are parsed; signed-int32 overflow is rejected.
// Admitted producers retain other reasons. Exceptions retain earlier effects.
// Serial owner use; callbacks must not replace the referenced caret/timeline
// before returning. Publication may transfer control; there are no later writes.
WaitCommandResult consume_wait_command(const ScriptTag& tag,
    const WaitCommandContext& context, WaitReasons& reasons,
    OwnedTextTimeline& text, const WaitCommandConsumers& consumers);

struct WaitPollContext {
    std::int32_t status = 0;
    std::uint32_t now = 0;
    bool automode_active = false;
    bool debug_skip_active = false;
};
struct WaitReasonConsumers {
    std::function<bool()> automode_timer_ready;
    // Same actual text owner and its existing clear lifecycle. This callback
    // queries only: Wait never starts, commits or advances a clear operation.
    std::function<bool()> text_clear_tween_finished;
    // An actual missing captured channel returns 0; nonzero means pending.
    std::function<std::int32_t(const WaitSoundTarget&)> sound_playing;
    // Actual missing named video returns false.
    std::function<bool(std::string_view)> video_playing;
    // Actual internal status0 + reason cleanup + GlyphOff, before callbacks.
    // No component writes to the caret after this potentially reentrant call.
    std::function<void()> release_status;
};
enum class WaitReasonResult {
    not_waiting, pending, timer, text_tween, text_clear_tween, sound, video
};

// Common normal reason stage for status1/3/4, reusing the Stop consumer.
// Parent owns earlier native mode/input/decision gates and frame evolution.
// No decision argument: status3/4 cannot be released by ordinary confirmation.
// No flags/deadline keeps Stop3 pending even after text has finished.
WaitReasonResult consume_wait_reasons(const WaitPollContext& context,
    const WaitReasons& reasons, const OwnedTextTimeline& text,
    const WaitReasonConsumers& consumers);
}
