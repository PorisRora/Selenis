// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/stop_commands.hpp"
#include "selenis/automode_events.hpp"
#include "selenis/audio.hpp"
#include "selenis/cpu_renderer.hpp"
#include "selenis/variables.hpp"
#include "selenis/wt_commands.hpp"
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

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
ScriptTag stop() { return {"stop", {{"time", "ignored"}, {"input", "not-a-number"}}, "synthetic-stop", 7}; }
void glyph(OwnedTextTimeline& text) {
    auto image = std::make_shared<RgbaImage>();
    image->width = image->height = 1;
    image->pixels = {255, 0, 0, 255};
    text.append_prepared_block({{{{image, 0, 0, 1, {0, 0, 1, 1}},
        {0, 0}, {}, Sampling::nearest, 1}}});
}
struct EventConsumer final : key_events::EventDispatcher {
    std::vector<ScriptTag> received;
    std::function<bool(const ScriptTag&)> effect;
    bool dispatch_event(const ScriptTag& tag) override {
        received.push_back(tag);
        return effect ? effect(tag) : false;
    }
};

// Original owning test consumers, not Runtime or a native scheduler claim.
struct Owner {
    OwnedTextTimeline text;
    InputController input;
    StopControlState controls;
    std::int32_t current = 0, previous = 0;
    std::vector<std::int32_t> publications;
    std::vector<SaveIntent> saved;
    std::vector<std::string> order;
    AutomodeCommandState automode;
    VariableStore variables;
    OwnedAutomodeEvents events;
    EventConsumer event_consumer;
    std::function<void()> after_status;
    std::function<void(const SaveIntent&)> after_save;
    std::vector<TextAlphaTween> normal{{-1, 10, 0, TextAlphaDirection::from_offset}};
    std::vector<TextAlphaTween> skip{{-1, 2, 0, TextAlphaDirection::from_offset}};
    std::size_t disable_calls = 0;

    Owner() {
        glyph(text);
        input.set_use_touch_hold(true);
        controls.stop_by_stop = false;
    }
    StopCommandConsumers consumers() {
        return {
            [this] { return controls; },
            [this] { return current; },
            [this](StopTweenSource source) {
                order.emplace_back("text-config");
                return source == StopTweenSource::skip ? skip : normal;
            },
            [this](std::int32_t value) {
                expect(value == 3, "Stop publication is not internal status3");
                expect(!text.was_tween_finished() || normal.empty(), "status published before real text assignment");
                previous = current;
                current = value;
                publications.push_back(value);
                order.emplace_back("status");
                if (after_status) after_status();
            },
            [this](const SaveIntent& intent) {
                expect(current == 3 && !input.settings().use_touch_hold,
                    "SaveIntent observed before state3/real hold policy");
                saved.push_back(intent);
                order.emplace_back("save");
                if (after_save) after_save(intent);
            },
            [this] {
                ++disable_calls;
                order.emplace_back("automode");
                const auto effects = set_automode_mode(automode, false, false);
                if (effects.status_value) variables.set("s.status.automode", *effects.status_value);
                events.consume_exit(effects.transition, event_consumer);
            }
        };
    }
    StopCommandResult execute(const ScriptTag& tag = stop()) {
        return consume_stop_command(tag, text, input, consumers());
    }
};

void real_text_input_save_and_repeated_stop() {
    Owner owner;
    owner.controls.autosave.apply({"autosave", {{"allow", "2"}}, "synthetic-policy", 1});
    expect(owner.input.touches_began(1, {2, 3}, 0), "real touch producer failed");
    auto tag = stop();
    tag.parameters["opaque"] = std::string(33, '$');
    const auto result = owner.execute(tag);
    expect(result.text.accepted_glyphs == 1 && result.text.scheduled_tweens == 1
        && result.text.previous_cursor == 0 && result.text.cursor == 1,
        "Stop did not assign/consume the actual text cursor");
    expect(owner.current == 3 && owner.previous == 0 && !owner.input.settings().use_touch_hold
        && owner.input.owns_touches(), "Stop lost status/hold or canceled a live touch");
    expect(result.save_dispatched && owner.saved.size() == 1
        && owner.saved[0].file == "autosave.dat" && !owner.saved[0].native_first_flag
        && !owner.saved[0].native_second_flag && owner.saved[0].source == "synthetic-stop"
        && owner.saved[0].line == 7, "story SaveIntent was not owned or incorrectly resolved");
    owner.text.advance(100);
    const auto dark = render_cpu(owner.text.draw_list(1, 1));
    owner.text.advance(110);
    const auto visible = render_cpu(owner.text.draw_list(1, 1));
    expect(dark.pixels[3] == 0 && visible.pixels[0] == 255 && visible.pixels[3] == 255,
        "Stop text assignment did not drive real glyph pixels");
    auto callbacks = owner.consumers();
    callbacks.publish_status = [&](std::int32_t value) {
        owner.previous = owner.current;
        owner.current = value;
        owner.publications.push_back(value);
    };
    const auto repeated = consume_stop_command(stop(), owner.text, owner.input, callbacks);
    expect(repeated.text.previous_cursor == 1 && repeated.text.cursor == 1
        && repeated.text.scheduled_tweens == 0 && owner.previous == 3
        && owner.publications.size() == 2 && owner.saved.size() == 2,
        "equal-state Stop was elided or lost the preserved cursor");
}

void empty_text_and_skip_banks() {
    Owner empty;
    empty.normal.clear();
    const auto assigned = empty.execute();
    expect(assigned.text.prepared_changed && assigned.text.scheduled_tweens == 0
        && assigned.text.accepted_glyphs == 1 && empty.text.draw_list(1, 1).commands.size() == 1,
        "empty tween vector skipped actual text preparation");
    expect(empty.saved.size() == 1 && empty.saved[0].file.empty(), "mode0 empty-name intent was dropped");
    empty.controls.autosave.apply({"autosave", {{"allow", "1"}}, {}, -1});
    empty.execute();
    expect(empty.saved.size() == 2 && empty.saved[1].file.empty()
        && empty.saved[1].autosave_mode == 1, "mode1 intent was silently suppressed");

    for (unsigned mask = 0; mask != 8; ++mask) {
        Owner owner;
        owner.controls.skip.allow = (mask & 1) != 0;
        owner.controls.skip.command_skip = (mask & 2) != 0;
        owner.controls.skip.control_skip = (mask & 4) != 0;
        const bool active = (mask & 1) && (mask & 6);
        const auto result = owner.execute();
        expect((result.tween_source == StopTweenSource::skip) == active
            && result.save_dispatched == !active, "ordinary skip bank/save gating differs");
        owner.text.advance(0);
        owner.text.advance(2);
        expect(owner.text.was_tween_finished() == active, "selected bank did not drive its real timeline");
    }
    Owner debug;
    debug.controls.skip.allow = false;
    debug.controls.debug_skip_target = -1;
    const auto result = debug.execute();
    expect(result.tween_source == StopTweenSource::skip && !result.save_dispatched
        && debug.saved.empty(), "disabled ordinary skip masked nonzero debug skip");
}

void actual_automode_exit_and_old14() {
    Owner owner;
    owner.current = 14;
    owner.controls.stop_by_stop = true;
    owner.automode.allow = owner.automode.active = true;
    owner.events.setonautomodeout({"setonautomodeout", {{"label", "exit"}}, "synthetic-event", 3}, "owned-program");
    owner.event_consumer.effect = [&](const ScriptTag& event) {
        expect(owner.current == 14 && owner.input.settings().use_touch_hold && owner.saved.empty(),
            "old14 failed to suppress only status/hold/Save");
        expect(event.parameters.at("file") == "owned-program" && event.parameters.at("label") == "exit",
            "actual automode exit registry lost owned event target");
        owner.previous = owner.current;
        owner.current = 15;
        return false;
    };
    const auto result = owner.execute();
    expect(!result.status_published && !result.save_dispatched && result.text.scheduled_tweens == 1
        && result.automode_disable_requested && !owner.automode.active && owner.current == 15
        && owner.event_consumer.received.size() == 1, "Stop discarded real old14 text/exit effects");
    const auto status = owner.variables.peek("s.status.automode");
    expect(status && script_value_text(*status) == "0", "actual automode system variable was not published");
    owner.current = 14;
    owner.execute();
    expect(owner.disable_calls == 2 && owner.event_consumer.received.size() == 1,
        "same-mode guard re-dispatched automode-out");
}

void live_gate_and_failure_boundaries() {
    Owner live;
    live.controls.stop_by_stop = true;
    live.after_status = [&] { live.controls.autosave.apply({"autosave", {{"allow", "2"}}, {}, -1}); };
    live.after_save = [&](const SaveIntent&) { live.controls.stop_by_stop = false; };
    const auto result = live.execute();
    expect(live.saved[0].file == "autosave.dat" && !result.automode_disable_requested
        && live.disable_calls == 0, "Stop cached pre-status policy or pre-Save auto gate");

    Owner suppressed;
    auto consumers = suppressed.consumers();
    consumers.text_tweens = [&](StopTweenSource source) {
        expect(source == StopTweenSource::selected_message, "initial normal bank changed retroactively");
        suppressed.controls.debug_skip_target = 5;
        return suppressed.normal;
    };
    consume_stop_command(stop(), suppressed.text, suppressed.input, consumers);
    expect(suppressed.saved.empty(), "Save suppression did not read controls after text assignment");

    Owner failed;
    failed.controls.stop_by_stop = true;
    failed.after_save = [](const SaveIntent&) { throw std::runtime_error("synthetic consumer failure"); };
    rejects([&] { failed.execute(); }, "Save consumer exception did not propagate");
    expect(failed.current == 3 && !failed.input.settings().use_touch_hold
        && failed.saved.size() == 1 && failed.disable_calls == 0,
        "Save failure rolled back prior text/status/hold or invoked later auto-off");
    failed.after_save = {};
    failed.normal.clear();
    failed.execute();
    expect(failed.saved.size() == 2 && failed.disable_calls == 1, "failed Stop could not be followed by another operation");

    Owner invalid;
    auto missing = invalid.consumers();
    missing.save = {};
    rejects([&] { consume_stop_command(stop(), invalid.text, invalid.input, missing); },
        "admitted SaveIntent silently succeeded without an actual consumer");
    expect(invalid.current == 3 && !invalid.input.settings().use_touch_hold
        && invalid.text.snapshot().messages[0].cursor == 1,
        "missing admitted Save consumer rewound earlier native-ordered effects");
    rejects([&] { invalid.execute({"wait", {}, {}, -1}); }, "non-Stop tag accepted");
    rejects([&] { invalid.execute({"stop", {}, std::string("x\0y", 3), 1}); }, "invalid source accepted");
    Owner bad_text;
    bad_text.normal.push_back(bad_text.normal[0]);
    rejects([&] { bad_text.execute(); }, "unsupported multi-tween configuration was guessed empty");
    expect(bad_text.current == 0 && bad_text.saved.empty() && bad_text.input.settings().use_touch_hold,
        "failed real text assignment published subsequent lifecycle effects");

    Owner skipped;
    skipped.controls.skip.command_skip = true;
    auto optional = skipped.consumers();
    optional.save = {};
    optional.disable_automode = {};
    const auto skipped_result = consume_stop_command(stop(), skipped.text, skipped.input, optional);
    expect(skipped.current == 3 && !skipped_result.save_dispatched
        && !skipped_result.automode_disable_requested, "suppressed Save required a provider");
    Owner frozen;
    frozen.current = 14;
    optional = frozen.consumers();
    optional.publish_status = {};
    optional.save = {};
    optional.disable_automode = {};
    const auto frozen_result = consume_stop_command(stop(), frozen.text, frozen.input, optional);
    expect(frozen.current == 14 && frozen.input.settings().use_touch_hold
        && !frozen_result.status_published && frozen_result.text.scheduled_tweens == 1,
        "old14 required suppressed status/save/auto consumers");
    Owner auto_off;
    auto_off.controls.stop_by_stop = true;
    optional = auto_off.consumers();
    optional.disable_automode = {};
    rejects([&] { consume_stop_command(stop(), auto_off.text, auto_off.input, optional); },
        "admitted automode gate silently succeeded without a real consumer");
    expect(auto_off.current == 3 && auto_off.saved.size() == 1,
        "missing admitted auto-off consumer rewound earlier status/save");
}

void existing_wait_order_and_real_completion() {
    Owner owner;
    owner.execute();
    StopWaitContext wait;
    wait.status = 3;
    std::size_t releases = 0, clear_queries = 0;
    StopWaitConsumers consumers;
    consumers.release_status = [&] {
        ++releases;
        owner.previous = owner.current;
        owner.current = 0;
        wait = {};
    };
    expect(consume_stop_wait(wait, owner.text, consumers) == StopWaitResult::pending && releases == 0,
        "reasonless Stop was converted to an automatically completed text wait");
    expect(consume_stop_wait(wait, owner.text, {}) == StopWaitResult::pending,
        "reasonless pending Stop required an unused release provider");
    wait.text_tween = true;
    wait.text_clear_tween = true;
    consumers.text_clear_tween_finished = [&] { ++clear_queries; return true; };
    expect(consume_stop_wait(wait, owner.text, consumers) == StopWaitResult::pending && clear_queries == 0,
        "pending text wait queried a later reason");
    owner.text.advance(1);
    owner.text.advance(11);
    expect(consume_stop_wait(wait, owner.text, consumers) == StopWaitResult::text_tween
        && releases == 1 && owner.current == 0 && !wait.text_tween && clear_queries == 0,
        "actual text completion did not invoke status/reason cleanup");
    wait.status = owner.current = 3;
    expect(consume_stop_wait(wait, owner.text, consumers) == StopWaitResult::pending,
        "finished text released a reasonless Stop");

    OwnedTextTimeline clear;
    glyph(clear);
    clear.assign_tweens({{-1, 3, 0, TextAlphaDirection::to_offset}}, true);
    clear.advance(0);
    wait.text_clear_tween = true;
    consumers.text_clear_tween_finished = [&] { return clear.was_tween_finished(); };
    expect(consume_stop_wait(wait, owner.text, consumers) == StopWaitResult::pending,
        "clear consumer ignored its actual tween handles");
    clear.advance(3);
    expect(consume_stop_wait(wait, owner.text, consumers) == StopWaitResult::text_clear_tween
        && releases == 2, "real clear timeline completion was not consumed");

    wait.status = owner.current = 3;
    wait.deadline = 50;
    wait.now = 50;
    expect(consume_stop_wait(wait, owner.text, consumers) == StopWaitResult::pending,
        "deadline equality released Stop");
    wait.now = 51;
    wait.text_tween = true;
    rejects([&] { consume_stop_wait(wait, owner.text, {}); },
        "actual timer completion silently succeeded without a release consumer");
    expect(consume_stop_wait(wait, owner.text, consumers) == StopWaitResult::timer && releases == 3,
        "expired timer was incorrectly combined with other reasons");
    wait.status = owner.current = 3;
    wait.deadline = 0;
    wait.now = 0xffffffffU;
    expect(consume_stop_wait(wait, owner.text, consumers) == StopWaitResult::pending,
        "zero deadline sentinel expired");
    wait.status = 1;
    expect(consume_stop_wait(wait, owner.text, {}) == StopWaitResult::not_stopped,
        "Stop poll consumed an ordinary confirmation wait");
}

void actual_captured_audio_and_unsupported_branches() {
    Owner owner;
    owner.execute();
    AudioService audio;
    PcmSound pcm;
    pcm.sample_rate = 48000;
    pcm.channels = 1;
    pcm.samples = {1000, 2000};
    const auto captured = audio.play("voice", pcm, {true, 1000, 0});
    StopWaitContext wait;
    wait.status = 3;
    wait.sound = wait.video = true;
    std::size_t releases = 0;
    StopWaitConsumers consumers;
    consumers.sound_playing = [&] { return audio.info(captured).playing; };
    consumers.release_status = [&] { ++releases; };
    expect(consume_stop_wait(wait, owner.text, consumers) == StopWaitResult::pending && releases == 0,
        "playing captured audio fell through to unsupported video");
    const auto replacement = audio.play("voice", pcm, {true, 1000, 0});
    expect(consume_stop_wait(wait, owner.text, consumers) == StopWaitResult::sound && releases == 1
        && audio.info(replacement).playing != 0, "sound completion queried latest replacement by name");
    audio.retire(captured);
    expect(consume_stop_wait(wait, owner.text, consumers) == StopWaitResult::sound && releases == 2,
        "retired captured object was treated as an indefinitely playing sound");
    wait.sound = false;
    rejects([&] { consume_stop_wait(wait, owner.text, consumers); }, "missing real video consumer guessed stopped");
    wait.video = false;
    wait.text_clear_tween = true;
    rejects([&] { consume_stop_wait(wait, owner.text, consumers); }, "missing clear consumer guessed finished");
    wait.text_clear_tween = false;
    wait.sound = true;
    consumers.sound_playing = {};
    rejects([&] { consume_stop_wait(wait, owner.text, consumers); }, "missing captured sound consumer guessed zero");
    wait.sound = false;
    wait.debug_skip_active = true;
    expect(consume_stop_wait(wait, owner.text, consumers) == StopWaitResult::pending, "ordinary stop stole the reconstruction boundary");
    expect(releases == 2, "unsupported branch released Stop");

    wait.debug_skip_active = false;
    wait.automode_active = true;
    wait.deadline = 1;
    wait.now = 2;
    rejects([&] { consume_stop_wait(wait, owner.text, consumers); }, "missing automode sync consumer guessed ready");
    const auto sync = audio.play("sync", pcm);
    consumers.automode_timer_ready = [&] { return audio.info(sync).playing != 1; };
    expect(consume_stop_wait(wait, owner.text, consumers) == StopWaitResult::pending,
        "automode timer ignored actual synchronization voice");
    audio.stop(sync);
    expect(consume_stop_wait(wait, owner.text, consumers) == StopWaitResult::timer && releases == 3,
        "automode timer did not consume actual synchronization completion");
}
}

int main() {
    try {
        real_text_input_save_and_repeated_stop();
        empty_text_and_skip_banks();
        actual_automode_exit_and_old14();
        live_gate_and_failure_boundaries();
        existing_wait_order_and_real_completion();
        actual_captured_audio_and_unsupported_branches();
        std::cout << "{\"scope\":\"original_stop_lifecycle_consumers_cpp\",\"status\":\"passed\",\"native_checks\":" << checks
            << ",\"embedded_lua_assertions\":\"not_applicable\",\"real_text_input_audio_consumers\":true"
            << ",\"owning_save_intent_consumer\":true,\"runtime_integrated\":false,\"native_engine_executed\":false"
            << ",\"not_executed\":[\"official_core\",\"runtime\",\"game\",\"windows\",\"android\",\"native_save_files\"]}\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "stop_command_contracts: " << error.what() << '\n';
        return 1;
    }
}
