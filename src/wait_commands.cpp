// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/wait_commands.hpp"
#include <limits>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
template<class Callback>
void require(const Callback& callback, const char* name) {
    if (!callback)
        throw std::invalid_argument(std::string("wait requires an actual ") + name + " consumer");
}

std::int32_t decimal_prefix(std::string_view text) {
    std::size_t index = 0;
    const auto whitespace = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
    };
    while (index < text.size() && whitespace(text[index])) ++index;
    bool negative = false;
    if (index < text.size() && (text[index] == '+' || text[index] == '-'))
        negative = text[index++] == '-';
    const std::uint32_t limit = negative ? 2147483648u : 2147483647u;
    std::uint32_t value = 0;
    while (index < text.size() && text[index] >= '0' && text[index] <= '9') {
        const auto digit = static_cast<std::uint32_t>(text[index++] - '0');
        if (value > (limit - digit) / 10)
            throw std::invalid_argument("wait decimal prefix exceeds signed int32 range");
        value = value * 10 + digit;
    }
    if (!negative) return static_cast<std::int32_t>(value);
    if (value == 2147483648u) return std::numeric_limits<std::int32_t>::min();
    return -static_cast<std::int32_t>(value);
}

std::string_view parameter(const ScriptTag& tag, const char* key) {
    const auto found = tag.parameters.find(key);
    return found == tag.parameters.end() ? std::string_view{} : found->second;
}

WaitReasonResult completion(StopWaitResult result) {
    switch (result) {
    case StopWaitResult::not_stopped: return WaitReasonResult::not_waiting;
    case StopWaitResult::pending: return WaitReasonResult::pending;
    case StopWaitResult::timer: return WaitReasonResult::timer;
    case StopWaitResult::text_tween: return WaitReasonResult::text_tween;
    case StopWaitResult::text_clear_tween: return WaitReasonResult::text_clear_tween;
    case StopWaitResult::sound: return WaitReasonResult::sound;
    case StopWaitResult::video: return WaitReasonResult::video;
    }
    throw std::logic_error("unknown common wait completion");
}
}

void clear_wait_reasons(WaitReasons& reasons) noexcept {
    reasons.deadline = 0;
    reasons.time = reasons.text_tween = reasons.text_clear_tween = false;
    reasons.sound = reasons.video = false;
}

WaitCommandResult consume_wait_command(const ScriptTag& tag,
    const WaitCommandContext& context, WaitReasons& reasons,
    OwnedTextTimeline& text, const WaitCommandConsumers& consumers) {
    if (tag.name != "wait") throw std::invalid_argument("expected native wait tag");
    const auto active = consumers;
    const auto input = decimal_prefix(parameter(tag, "input"));
    WaitCommandResult result;
    result.requested_status = input == 1 ? 1 : 4;
    if (input == 2 && should_bypass_input_two_wait(context.skip, context.debug_skip_target))
        return result;

    const auto se = tag.parameters.find("se");
    if (se != tag.parameters.end()) {
        require(active.resolve_sound, "sound-channel registry");
        const auto channel = active.resolve_sound(se->second);
        if (!channel) { result.branch = WaitBranch::unknown_sound; return result; }
        WaitSoundTarget target{se->second, *channel};
        const auto time = tag.parameters.find("time");
        if (time != tag.parameters.end()) {
            require(active.sound_start_time, "sound start-time query");
            const auto start = active.sound_start_time(target);
            if (!start || *start == 0) { result.branch = WaitBranch::no_sound_start; return result; }
            const auto duration = decimal_prefix(time->second);
            reasons.time = true;
            reasons.deadline = *start + static_cast<std::uint32_t>(duration);
            result.branch = WaitBranch::sound_time;
        } else {
            reasons.sound_target = std::move(target);
            reasons.sound = true;
            result.branch = WaitBranch::sound;
        }
    } else if (const auto video = tag.parameters.find("video"); video != tag.parameters.end()) {
        reasons.video_name = video->second;
        reasons.video = true;
        result.branch = WaitBranch::video;
    } else {
        const auto scenario = decimal_prefix(parameter(tag, "scenario"));
        if (scenario == 2) {
            reasons.text_clear_tween = true;
            result.branch = WaitBranch::text_clear_tween;
        } else {
            if (scenario == 1) {
                reasons.text_tween = true;
                result.branch = WaitBranch::text_tween;
                result.tween_source = StopTweenSource::selected_message;
            } else {
                const auto duration = decimal_prefix(parameter(tag, "time"));
                reasons.time = true;
                reasons.deadline = context.now + static_cast<std::uint32_t>(duration);
                result.branch = WaitBranch::time;
                result.tween_source = ordinary_skip_active(context.skip) || context.debug_skip_target != 0
                    ? StopTweenSource::skip : StopTweenSource::selected_message;
            }
            require(active.text_tweens, "text-configuration");
            const auto specs = active.text_tweens(*result.tween_source);
            result.text = active.assign_text ? active.assign_text(specs) : text.assign_tweens(specs, true);
        }
    }

    require(active.status, "script-status");
    if (active.status() != 14) {
        require(active.publish_status, "internal status publication");
        active.publish_status(result.requested_status);
        result.status_published = true;
    }
    return result;
}

WaitReasonResult consume_wait_reasons(const WaitPollContext& context,
    const WaitReasons& reasons, const OwnedTextTimeline& text,
    const WaitReasonConsumers& consumers) {
    if (context.status != 1 && context.status != 3 && context.status != 4)
        return WaitReasonResult::not_waiting;
    // Snapshot provider payloads before a query/release can mutate live owners.
    const auto owned = reasons;
    const auto active = consumers;
    StopWaitContext common;
    common.status = 3; // Adapter to the shared ordered reason stage, not SetStatus.
    common.now = context.now;
    common.deadline = owned.deadline;
    common.automode_active = context.automode_active;
    common.debug_skip_active = context.status == 3 && context.debug_skip_active;
    common.text_tween = owned.text_tween;
    common.text_clear_tween = owned.text_clear_tween;
    common.sound = owned.sound;
    common.video = owned.video;
    StopWaitConsumers queries;
    queries.automode_timer_ready = active.automode_timer_ready;
    queries.text_clear_tween_finished = active.text_clear_tween_finished;
    queries.release_status = active.release_status;
    if (active.sound_playing) {
        queries.sound_playing = [query = active.sound_playing, target = owned.sound_target] {
            return query(target);
        };
    }
    if (active.video_playing) {
        queries.video_playing = [query = active.video_playing, name = owned.video_name] {
            return query(name);
        };
    }
    return completion(consume_stop_wait(common, text, queries));
}
}
