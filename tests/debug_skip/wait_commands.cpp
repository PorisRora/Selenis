// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/wait_commands.hpp"
#include "selenis/audio.hpp"
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <utility>

using namespace selenis;
namespace {
std::size_t checks = 0;
void expect(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
    ++checks;
}
template<class Function> void rejects(Function&& action, const char* message) {
    try { action(); }
    catch (const std::exception&) { expect(true, message); return; }
    throw std::runtime_error(message);
}
ScriptTag wait(std::map<std::string, std::string> parameters = {}) {
    return {"wait", std::move(parameters), "synthetic-wait", 3};
}
void glyph(OwnedTextTimeline& text) {
    auto image = std::make_shared<RgbaImage>();
    image->width = image->height = 1;
    image->pixels = {255, 0, 0, 255};
    text.append_prepared_block({{{{image, 0, 0, 1, {0, 0, 1, 1}},
        {0, 0}, {}, Sampling::nearest, 1}}});
}

struct Owner {
    OwnedTextTimeline text;
    WaitReasons reasons;
    WaitCommandContext context;
    std::int32_t current = 0, previous = 0;
    std::size_t publications = 0, releases = 0, configurations = 0;
    std::vector<TextAlphaTween> normal{{-1, 10, 0, TextAlphaDirection::from_offset}};
    std::vector<TextAlphaTween> skip{{-1, 2, 0, TextAlphaDirection::from_offset}};

    Owner() { glyph(text); context.now = 100; }
    WaitCommandConsumers command_consumers() {
        WaitCommandConsumers consumers;
        consumers.status = [this] { return current; };
        consumers.publish_status = [this](std::int32_t next) {
            previous = current;
            current = next;
            ++publications;
        };
        consumers.text_tweens = [this](StopTweenSource source) {
            ++configurations;
            return source == StopTweenSource::skip ? skip : normal;
        };
        return consumers;
    }
    WaitReasonConsumers reason_consumers() {
        WaitReasonConsumers consumers;
        consumers.release_status = [this] {
            previous = current;
            current = 0;
            clear_wait_reasons(reasons);
            ++releases;
        };
        return consumers;
    }
    WaitCommandResult command(const ScriptTag& tag) {
        return consume_wait_command(tag, context, reasons, text, command_consumers());
    }
    WaitReasonResult poll(std::uint32_t now, const WaitReasonConsumers& consumers) {
        return consume_wait_reasons({current, now, false, false}, reasons, text, consumers);
    }
};

// An original channel owner over real PCM objects. Start time is recorded at
// the owner's supplied Play clock and cleared by its real Stop operation.
// It is not an AudioService/native start-time implementation claim.
struct SoundChannels {
    struct Channel { AudioHandle handle = 0; std::uint32_t start = 0; };
    AudioService audio;
    std::map<std::uint64_t, Channel> channels;
    std::map<std::string, std::uint64_t> names;
    std::size_t resolutions = 0, starts = 0, playing_queries = 0;
    void play(std::string name, std::uint64_t channel, std::uint32_t now) {
        PcmSound pcm;
        pcm.sample_rate = 48000;
        pcm.channels = 1;
        pcm.samples = {1000, 2000};
        const auto handle = audio.play(name, std::move(pcm), {true, 1000, 0});
        channels[channel] = {handle, now};
        names[std::move(name)] = channel;
    }
    void stop(std::uint64_t channel) {
        auto& owned = channels.at(channel);
        audio.stop(owned.handle);
        owned.start = 0;
    }
    std::optional<std::uint64_t> resolve(std::string_view name) {
        ++resolutions;
        const auto found = names.find(std::string(name));
        if (found == names.end()) return std::nullopt;
        return found->second;
    }
    std::optional<std::uint32_t> start(const WaitSoundTarget& target) {
        ++starts;
        const auto found = channels.find(target.channel);
        if (found == channels.end() || !audio.contains(found->second.handle)) return std::nullopt;
        return found->second.start;
    }
    std::int32_t playing(const WaitSoundTarget& target) {
        ++playing_queries;
        const auto found = channels.find(target.channel);
        return found == channels.end() ? 0 : audio.info(found->second.handle).playing;
    }
    void bind(WaitCommandConsumers& consumers) {
        consumers.resolve_sound = [this](std::string_view name) { return resolve(name); };
        consumers.sound_start_time = [this](const WaitSoundTarget& target) { return start(target); };
    }
};

void ordinary_time_and_text() {
    Owner owner;
    const auto result = owner.command(wait({{"time", " \t+5tail"}, {"unused", "ignored"}}));
    expect(result.branch == WaitBranch::time && result.status_published && owner.current == 4,
        "ordinary Wait did not publish uninterruptible4");
    expect(owner.reasons.time && owner.reasons.deadline == 105 && !owner.reasons.text_tween,
        "ordinary timer producer inferred a text flag");
    expect(result.text && result.text->scheduled_tweens == 1 && !owner.text.was_tween_finished(),
        "ordinary timer omitted real AssignTween");
    const auto consumers = owner.reason_consumers();
    expect(owner.poll(105, consumers) == WaitReasonResult::pending && owner.current == 4,
        "deadline equality released a wait");
    expect(owner.poll(106, consumers) == WaitReasonResult::timer && owner.current == 0
        && owner.reasons.deadline == 0 && !owner.reasons.time && !owner.text.was_tween_finished(),
        "timer completion incorrectly required text or omitted real cleanup");

    Owner absent;
    absent.normal.clear();
    const auto empty = absent.command(wait());
    expect(absent.reasons.time && absent.reasons.deadline == 100 && empty.text
        && empty.text->accepted_glyphs == 1 && empty.text->scheduled_tweens == 0,
        "missing time/empty tween configuration was treated as a noop");
    expect(absent.text.snapshot().messages.front().cursor == 1,
        "empty AssignTween did not consume the genuine glyph cursor");
    Owner zero;
    zero.context.now = 0;
    zero.command(wait());
    expect(zero.reasons.time && zero.reasons.deadline == 0
        && zero.poll(UINT32_MAX, zero.reason_consumers()) == WaitReasonResult::pending,
        "zero deadline flag became an expiring deadline");
}

void defaults_prefixes_and_skip_gates() {
    Owner decision;
    decision.command(wait({{"time", "-1 trailing"}, {"input", " +1tail"}}));
    expect(decision.current == 1 && decision.reasons.deadline == 99,
        "input/time prefix or signed addition changed");
    Owner wrapped;
    wrapped.context.now = UINT32_MAX;
    wrapped.command(wait({{"time", "1"}, {"input", "-1"}}));
    expect(wrapped.current == 4 && wrapped.reasons.time && wrapped.reasons.deadline == 0,
        "low32 timer addition or non-one input changed");
    Owner minimum;
    minimum.command(wait({{"time", "-2147483648"}}));
    expect(minimum.reasons.deadline == 100u + 2147483648u, "int32 minimum prefix overflowed");
    Owner nul;
    nul.command(wait({{"time", std::string("2\0" "2147483648", 12)}}));
    expect(nul.reasons.deadline == 102, "numeric parser scanned beyond the C-string NUL");
    for (const auto* value : {"2147483648", "-2147483649"}) {
        Owner invalid;
        rejects([&] { invalid.command(wait({{"time", value}})); }, "numeric overflow was admitted");
        expect(!invalid.reasons.time && invalid.publications == 0, "rejected numeric policy published status");
    }
    Owner skipped;
    skipped.context.skip.command_skip = true;
    skipped.reasons.deadline = 55;
    skipped.reasons.text_clear_tween = true;
    auto result = consume_wait_command(wait({{"input", "2tail"}, {"time", "2147483648"}}),
        skipped.context, skipped.reasons, skipped.text, {});
    expect(result.branch == WaitBranch::bypassed && skipped.reasons.deadline == 55
        && skipped.reasons.text_clear_tween && skipped.configurations == 0,
        "input2 bypass required consumers or cleared an old reason");
    skipped.context.skip.allow = false;
    skipped.context.debug_skip_target = 7;
    result = consume_wait_command(wait({{"input", "2"}}), skipped.context, skipped.reasons, skipped.text, {});
    expect(result.branch == WaitBranch::bypassed, "allow=false masked genuine debug input2 bypass");
    Owner allowed;
    allowed.context.skip.command_skip = true;
    const auto time = allowed.command(wait({{"time", "5"}, {"input", "0"}}));
    expect(time.tween_source == StopTweenSource::skip && time.text->scheduled_tweens == 1,
        "ordinary skipped Wait used the normal tween bank");
    allowed.text.advance(0);
    allowed.text.advance(2);
    expect(allowed.text.was_tween_finished(), "skip bank was only recorded, not assigned");
}

void scenario_one_and_persistent_reasons() {
    Owner owner;
    owner.context.skip.command_skip = true;
    owner.context.debug_skip_target = 2;
    owner.reasons.deadline = 900;
    owner.reasons.time = owner.reasons.sound = owner.reasons.video = true;
    owner.reasons.sound_target = {"captured", 0};
    owner.reasons.video_name = "retained-video";
    const auto result = owner.command(wait({{"scenario", "1tail"}, {"time", "2147483648"}}));
    expect(result.branch == WaitBranch::text_tween && result.tween_source == StopTweenSource::selected_message
        && owner.reasons.text_tween && owner.reasons.deadline == 900 && owner.reasons.time
        && owner.reasons.sound && owner.reasons.video,
        "scenario1 did not use the normal vector or erased existing reasons");
    auto consumers = owner.reason_consumers();
    std::size_t later_queries = 0;
    consumers.text_clear_tween_finished = [&] { ++later_queries; throw std::runtime_error("unreached clear"); return false; };
    owner.reasons.text_clear_tween = true;
    expect(owner.poll(100, consumers) == WaitReasonResult::pending && later_queries == 0,
        "pending text reason fell through to clear/sound/video");
    owner.text.advance(0);
    owner.text.advance(2);
    expect(!owner.text.was_tween_finished(), "scenario1 incorrectly consumed the skip vector");
    owner.text.advance(10);
    expect(owner.poll(100, consumers) == WaitReasonResult::text_tween && later_queries == 0,
        "finished earlier reason was combined with later unsupported providers");
    owner.current = 3;
    expect(owner.poll(1000, consumers) == WaitReasonResult::pending && owner.current == 3,
        "finished text automatically unlocked genuine reasonless Stop");
}

void scenario_two_queries_same_clear_lifecycle() {
    Owner owner;
    auto staged = owner.text.stage_clear_selected();
    const auto before = owner.text.snapshot();
    auto commands = owner.command_consumers();
    commands.text_tweens = {};
    const auto result = consume_wait_command(wait({{"scenario", "2tail"}, {"time", "2147483648"}}),
        owner.context, owner.reasons, owner.text, commands);
    expect(result.branch == WaitBranch::text_clear_tween && owner.current == 4
        && owner.reasons.text_clear_tween && !result.text && owner.configurations == 0,
        "scenario2 created a tween/timer or parsed an unused time");
    expect(owner.text.has_staged_clear() && owner.text.snapshot().stats.glyphs == before.stats.glyphs,
        "Wait committed or altered an existing clear operation");
    rejects([&] { owner.poll(200, owner.reason_consumers()); }, "missing clear lifecycle was guessed complete");
    auto consumers = owner.reason_consumers();
    std::size_t clear_queries = 0;
    consumers.text_clear_tween_finished = [&] {
        ++clear_queries;
        return owner.text.was_clear_tween_finished();
    };
    expect(owner.poll(200, consumers) == WaitReasonResult::text_clear_tween && clear_queries == 1
        && owner.current == 0 && !owner.reasons.text_clear_tween && owner.text.has_staged_clear(),
        "clear reservation fabricated an active manager record or was committed by the wait consumer");
    expect(owner.text.can_commit_clear(staged) && owner.text.commit_clear(std::move(staged))
        && owner.text.stats().glyphs == 0, "actual same-owner clear did not remove glyphs");
    expect(owner.poll(200, consumers) == WaitReasonResult::not_waiting && clear_queries == 1,
        "released reason was queried again after committing its separate reservation");

    Owner animated;
    auto out = animated.text.stage_clear_selected({{-1,10,0,TextAlphaDirection::to_offset,true}});
    expect(animated.text.commit_clear(std::move(out)), "real out setup failed");
    animated.command(wait({{"scenario","2"}}));
    auto actual_consumers = animated.reason_consumers();
    actual_consumers.text_clear_tween_finished = [&] { return animated.text.was_clear_tween_finished(); };
    expect(animated.poll(100,actual_consumers) == WaitReasonResult::pending, "unexecuted real out was guessed complete");
    animated.text.advance(100);
    expect(animated.poll(110,actual_consumers) == WaitReasonResult::pending, "elapsed time replaced manager completion");
    animated.text.advance(110);
    expect(animated.poll(110,actual_consumers) == WaitReasonResult::text_clear_tween
        && animated.current == 0 && animated.text.owner_has_outgoing_page(animated.text.message_owner("")),
        "real clear completion did not release scenario2 or destroyed its retained old page");

    Owner idle_clear;
    idle_clear.text.assign_tweens(idle_clear.normal, true);
    idle_clear.command(wait({{"scenario", "2"}}));
    auto idle_queries = idle_clear.reason_consumers();
    idle_queries.text_clear_tween_finished = [&] { return idle_clear.text.was_clear_tween_finished(); };
    expect(!idle_clear.text.was_tween_finished() && idle_clear.text.was_clear_tween_finished(),
        "idle clear lifecycle was inferred from active display tween handles");
    expect(idle_clear.poll(200, idle_queries) == WaitReasonResult::text_clear_tween
        && !idle_clear.text.was_tween_finished() && idle_clear.text.stats().glyphs == 1,
        "scenario2 incorrectly required display completion or an empty text page");

    Owner old14;
    old14.current = 14;
    auto guarded = old14.command_consumers();
    guarded.publish_status = {};
    const auto held = consume_wait_command(wait({{"scenario", "2"}}), old14.context,
        old14.reasons, old14.text, guarded);
    expect(old14.reasons.text_clear_tween && old14.current == 14 && !held.status_published,
        "old14 guard incorrectly suppressed reason production");
}

void sound_precedence_start_time_and_captured_channel() {
    SoundChannels sound;
    sound.play("voice", 0, 20);
    Owner owner;
    auto commands = owner.command_consumers();
    sound.bind(commands);
    const auto result = consume_wait_command(wait({{"se", "voice"}, {"video", "unused"},
        {"scenario", "2147483648"}, {"input", "1"}}), owner.context, owner.reasons, owner.text, commands);
    expect(result.branch == WaitBranch::sound && owner.reasons.sound && !owner.reasons.video
        && !owner.reasons.time && owner.current == 1 && owner.configurations == 0
        && owner.reasons.sound_target.channel == 0, "se priority or valid channel-zero capture changed");
    auto consumers = owner.reason_consumers();
    consumers.sound_playing = [&](const WaitSoundTarget& target) { return sound.playing(target); };
    expect(owner.poll(1000, consumers) == WaitReasonResult::pending, "real playing channel completed early");
    sound.play("other", 1, 40);
    sound.names["voice"] = 1;
    sound.stop(0);
    expect(owner.poll(1000, consumers) == WaitReasonResult::sound && sound.audio.info(sound.channels.at(1).handle).playing,
        "captured sound wait was redirected through a changed name mapping");

    Owner relative;
    relative.context.now = 900;
    commands = relative.command_consumers();
    sound.bind(commands);
    auto timed = consume_wait_command(wait({{"se", "other"}, {"time", "6tail"}}), relative.context,
        relative.reasons, relative.text, commands);
    expect(timed.branch == WaitBranch::sound_time && relative.reasons.time
        && relative.reasons.deadline == 46 && !relative.reasons.sound && relative.configurations == 0,
        "sound-relative time used now/duration or created a sound reason");
    expect(relative.poll(47, relative.reason_consumers()) == WaitReasonResult::timer,
        "relative timer required the sound to stop");
    Owner inactive;
    commands = inactive.command_consumers();
    sound.bind(commands);
    auto early = consume_wait_command(wait({{"se", "voice-missing"}, {"time", "2147483648"}}),
        inactive.context, inactive.reasons, inactive.text, commands);
    expect(early.branch == WaitBranch::unknown_sound && inactive.publications == 0 && !inactive.reasons.time,
        "unknown se required a time/status consumer or mutated reasons");
    commands.status = {};
    sound.stop(1);
    early = consume_wait_command(wait({{"se", "other"}, {"time", "2147483648"}}),
        inactive.context, inactive.reasons, inactive.text, commands);
    expect(early.branch == WaitBranch::no_sound_start && inactive.publications == 0 && !inactive.reasons.time,
        "zero actual sound start was substituted or unused time was parsed");
    sound.audio.retire(sound.channels.at(1).handle);
    early = consume_wait_command(wait({{"se", "other"}, {"time", "1"}}), inactive.context,
        inactive.reasons, inactive.text, commands);
    expect(early.branch == WaitBranch::no_sound_start, "missing live sound fabricated a start time");
}

void video_and_lazy_provider_requirements() {
    Owner owner;
    auto commands = owner.command_consumers();
    commands.text_tweens = {};
    const auto result = consume_wait_command(wait({{"video", "owned-video"}, {"scenario", "2147483648"},
        {"time", "2147483648"}}), owner.context, owner.reasons, owner.text, commands);
    expect(result.branch == WaitBranch::video && owner.reasons.video
        && owner.reasons.video_name == "owned-video" && owner.configurations == 0,
        "video presence did not bypass lower fields/text");
    rejects([&] { owner.poll(100, owner.reason_consumers()); }, "absent video provider was treated as a noop success");
    owner.reasons.deadline = 100;
    expect(owner.poll(101, owner.reason_consumers()) == WaitReasonResult::timer,
        "higher completed timer required an unreachable video provider");
    Owner missing;
    rejects([&] { missing.command(wait({{"se", "voice"}})); }, "missing sound registry guessed unknown channel");
    commands = missing.command_consumers();
    commands.resolve_sound = [](std::string_view) { return std::optional<std::uint64_t>{0}; };
    rejects([&] { consume_wait_command(wait({{"se", "voice"}, {"time", "1"}}), missing.context,
        missing.reasons, missing.text, commands); }, "missing start-time provider substituted current time");
    rejects([&] { missing.command({"stop", {}, {}, -1}); }, "Wait consumed another tag");
}

void copied_carets_timer_roles_and_release_reentry() {
    Owner owner;
    owner.reasons.deadline = 9;
    owner.reasons.time = owner.reasons.text_clear_tween = true;
    owner.reasons.sound = owner.reasons.video = true;
    owner.reasons.sound_target = {"old-sound", 7};
    owner.reasons.video_name = "old-video";
    const auto caller = owner.reasons;
    clear_wait_reasons(owner.reasons);
    expect(owner.reasons.deadline == 0 && !owner.reasons.time && !owner.reasons.text_clear_tween
        && !owner.reasons.sound && !owner.reasons.video && owner.reasons.sound_target.name == "old-sound"
        && owner.reasons.video_name == "old-video", "internal0 clear lost flags or retained payload ownership");
    owner.reasons = caller;
    expect(owner.reasons.deadline == 9 && owner.reasons.sound_target.channel == 7 && owner.reasons.video,
        "owned caller copy did not restore reasons/targets");
    owner.current = 0; // Silent status change: reasons intentionally remain.
    expect(owner.poll(10, {}) == WaitReasonResult::not_waiting && owner.reasons.time,
        "silent0 consumed or cleared existing reasons");
    owner.current = 3;
    auto consumers = owner.reason_consumers();
    consumers.release_status = [&] {
        clear_wait_reasons(owner.reasons);
        owner.current = 0;
        ++owner.releases;
        // Real owner publication may install a different caret before return.
        owner.reasons = {};
        owner.reasons.deadline = 200;
        owner.reasons.text_clear_tween = true;
        owner.current = 4;
    };
    expect(owner.poll(10, consumers) == WaitReasonResult::timer && owner.current == 4
        && owner.reasons.deadline == 200 && owner.reasons.text_clear_tween,
        "component cleared the new caret after a release callback transfer");
    owner.reasons = {};
    owner.reasons.deadline = 20; // Other actual producer can omit time flag.
    owner.current = 3;
    expect(owner.poll(21, owner.reason_consumers()) == WaitReasonResult::timer,
        "timer polling incorrectly depended on the getter time flag");
    owner.current = 3;
    expect(owner.poll(1000, {}) == WaitReasonResult::pending && owner.current == 3,
        "reasonless Stop fabricated a deadline/decision");
    owner.reasons.deadline = 1;
    rejects([&] { consume_wait_reasons({3, 2, true, false}, owner.reasons, owner.text,
        owner.reason_consumers()); }, "automode expiry fabricated a synchronization consumer");
    expect(consume_wait_reasons({3, 2, false, true}, owner.reasons, owner.text,
        owner.reason_consumers()) == WaitReasonResult::pending, "ordinary timer released debug stop");
    expect(consume_wait_reasons({1, 2, false, true}, owner.reasons, owner.text,
        owner.reason_consumers()) == WaitReasonResult::timer, "pre-target click wait lost its deadline");
}

void sound_snapshot_and_live_status_publication() {
    Owner owner;
    owner.current = 4;
    owner.reasons.sound = true;
    owner.reasons.sound_target = {"captured", 8};
    SoundChannels sounds;
    sounds.play("captured", 8, 1);
    sounds.stop(8);
    auto consumers = owner.reason_consumers();
    consumers.sound_playing = [&](const WaitSoundTarget& target) {
        owner.reasons.sound_target = {"new", 9};
        expect(target.name == "captured" && target.channel == 8,
            "query target was borrowed from mutable live reasons");
        return sounds.playing(target);
    };
    expect(owner.poll(2, consumers) == WaitReasonResult::sound, "captured query mutation corrupted completion");
    Owner held;
    auto commands = held.command_consumers();
    const auto original = commands.text_tweens;
    commands.text_tweens = [&](StopTweenSource source) {
        held.current = 14;
        return original(source);
    };
    commands.publish_status = {};
    const auto result = consume_wait_command(wait({{"scenario", "1"}}), held.context,
        held.reasons, held.text, commands);
    expect(result.text && held.reasons.text_tween && !result.status_published && held.current == 14,
        "SetStatus guard used stale status from before the real text provider");
}
}

int main() {
    try {
        ordinary_time_and_text();
        defaults_prefixes_and_skip_gates();
        scenario_one_and_persistent_reasons();
        scenario_two_queries_same_clear_lifecycle();
        sound_precedence_start_time_and_captured_channel();
        video_and_lazy_provider_requirements();
        copied_carets_timer_roles_and_release_reentry();
        sound_snapshot_and_live_status_publication();
        std::cout << "{\"scope\":\"original_wait_reason_consumers_cpp\",\"status\":\"passed\",\"native_checks\":" << checks
            << ",\"embedded_lua_assertions\":\"not_applicable\",\"real_owned_text_and_pcm_consumers\":true"
            << ",\"native_engine_executed\":false,\"official_binary_executed\":false"
            << ",\"clear_test_scope\":\"same_owner_empty_clear_commit_and_observed_nonempty_alpha_out_handles\",\"runtime_integrated\":false"
            << ",\"not_executed\":[\"official_core\",\"runtime\",\"game\",\"windows\",\"android\",\"video\"]}\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "wait_command_contracts: " << error.what() << '\n';
        return 1;
    }
}
