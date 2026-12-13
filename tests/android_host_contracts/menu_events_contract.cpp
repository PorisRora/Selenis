// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/runtime.hpp"
#include "selenis/native_bow_serializer.hpp"
#include "selenis/layer_event_registry.hpp"
#include "selenis/cpu_renderer.hpp"

#include <iostream>
#include <stdexcept>
#include <vector>

namespace {
using namespace selenis;
using Params = std::map<std::string, std::string>;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

struct Menu {
    std::shared_ptr<IsolatedFileStore> store;
    bool reject_transition = false;
    unsigned renders = 0;
    Runtime game;

    explicit Menu(std::shared_ptr<IsolatedFileStore> files)
        : store(std::move(files)), game(std::make_shared<HeadlessHost>(),
              std::make_shared<MemoryResources>(), [&] {
                  RuntimeOptions o;
                  o.screen_dimensions = ScreenDimensions{96, 48};
                  o.reference_command_profile = ReferenceCommandProfile::android_arm64_rev3294;
                  o.story_save = [](const SaveIntent&) {};
                  auto& opt = o.story_slots.emplace();
                  opt.compatibility.parser_id = opt.compatibility.parser_version = 1;
                  opt.compatibility.encoding_id = opt.compatibility.encoding_version = 1;
                  opt.compatibility.resource_collection_sha1.fill(1);
                  opt.compatibility.parser_configuration_sha1.fill(2);
                  opt.store = store;
                  opt.slot_namespace = "save";
                  opt.write_native_bows = true;
                  o.transition_frame_renderer = [this](const DrawList& draw, RenderLimits limits) {
                      ++renders;
                      if (reject_transition) throw std::runtime_error("menu transition refused");
                      return render_cpu(draw, limits);
                  };
                  return o;
              }()) {
        game.register_program("menu.iet", {{"wait", {{"input","1"}}, "menu.iet", 1}});
        game.start_script("menu.iet");
        game.step_script_frame(0);
    }
    void command(const std::string& name, Params args = {}) {
        game.dispatch_tag({name, std::move(args), "menu.iet", 1});
    }
    void event(const std::string& path, const std::string& mode, const char* type = "click") {
        command("lyevent", {{"id",path},{"mode",mode},{"type",type}});
    }
    void add(const std::string& name) {
        command("lyc", {{"id",name},{"width","5"},{"height","5"},{"color","3366cc"}});
        event(name, "init");
        event(name, "init", "rollover");
    }
    void expect(const std::string& path, bool next, bool enabled) {
        const auto state = game.layer_event_state(path, next);
        check(state && state->callback_present[0] && state->enabled[0] == enabled,
              "click mode or binding changed");
        check(state->callback_present[1] && state->enabled[1], "unrelated event changed");
    }
    auto pixels() { return render_cpu(game.draw_list(96, 48)).pixels; }
};

void group_edits() {
    Menu p(std::make_shared<IsolatedFileStore>());
    p.add("01.02.1");
    p.add("1.2.2");
    p.add("1.2.inner.4");
    p.add("1.20.4");
    p.event("1.2","init");
    p.event("1.02","disable");
    p.expect("1.2.1", true, false);
    p.expect("1.2.inner.4", true, false);
    p.expect("1.20.4", true, true);
    check(!p.game.layer_event_state("1.2.1", false), "unflipped child visible");
    p.command("flip");
    const auto owner = p.game.layer_property_view("1.2.1")->event_state();
    const auto old = owner->read();
    p.add("1.2.3");
    for (int i = 0; i < 12; ++i) {
        // Frame-stage hit sampling can advance the holder independently.
        const auto revision = owner->revision();
        const bool on = i % 3 != 2;
        p.event("1.2", on ? "enable" : "disable");
        check(owner->revision() == revision + 1, "missing or double holder publication");
        check(!old->state.enabled[0], "previous snapshot mutated");
        for (bool next : {false, true}) {
            p.expect("1.2.1", next, on);
            p.expect("1.2.inner.4", next, on);
            p.expect("1.20.4", next, true);
        }
        p.expect("1.2.3", true, on);
        check(!p.game.layer_event_state("1.2.3", false), "new child leaked into CURRENT");
        p.game.step_script_frame(17 * (i + 1));
    }
    p.event("1.2","reset");
    check(!p.game.layer_event_state("1.2",true)->callback_present[0], "group reset missed");
    p.expect("1.2.1", true, false);
    p.command("flip");
    p.expect("1.2.3", false, false);
    // The exact same group spelling gets a new subtree before the next flip.
    p.command("lydel", {{"id","1.2"}});
    p.add("1.2.fresh");
    p.event("1.2","disable");
    p.expect("1.2.fresh", true, false);
    p.expect("1.20.4", true, true);
    check(!p.game.layer_event_state("1.2.1", true), "old targets survived a rebuild");
}

void rollback_during_group_preparation() {
    Menu p(std::make_shared<IsolatedFileStore>());
    p.add("2.inner.1");
    p.add("2.inner.2");
    p.add("20.1");
    p.command("flip");
    const auto first = p.game.layer_property_view("2.inner.1")->event_state();
    const auto last = p.game.layer_property_view("2.inner.2")->event_state();
    const auto prior = first->read();
    const auto revision = first->revision();
    const auto pixels = p.pixels();
    // Fill the second holder with live, unpublished candidates. The first
    // holder must be untouched if preparing the second one fails.
    std::vector<LayerEventEdit> leases;
    bool full = false;
    try {
        while (leases.size() <= LayerEventHolder::maximum_retained_values)
            leases.push_back(last->prepare(*last->read()));
    } catch (const std::length_error&) { full = true; }
    check(full && !leases.empty(), "test did not reach the holder limit");
    bool rejected = false;
    try { p.event("2", "disable"); }
    catch (const std::exception& error) {
        // dispatch_tag returns failures through a protected Lua call.
        rejected = std::string(error.what()).find("event property retained value limit exceeded")
                != std::string::npos;
    }
    check(rejected && first->revision() == revision && first->read() == prior,
          "partial publication after a group preparation error");
    for (bool next : {false, true}) {
        p.expect("2.inner.1", next, true);
        p.expect("2.inner.2", next, true);
        p.expect("20.1", next, true);
    }
    check(p.pixels() == pixels, "failed edit changed the displayed scene");
    leases.clear();
    p.event("2", "disable");
    p.expect("2.inner.1", false, false);
    p.expect("2.inner.2", true, false);
    p.expect("20.1", false, true);
    check(prior->state.enabled[0], "retry mutated a held snapshot");
}

void live_listener_budget() {
    LayerEventRegistry full, small({8,128});
    check(full.attach(1) && small.bind(1, full.holder(1)), "cannot share a holder");
    const ScriptTag big{"lyevent", {{"type","click"},{"mode","init"},{"blob",std::string(320,'a')}},"menu",0};
    const ScriptTag plain{"lyevent", {{"type","click"},{"mode","init"}},"menu",0};
    check(full.apply(1, big), "large registry publication failed");
    bool rejected = false;
    try { small.set_previous_hit(1, true); }
    catch (const std::length_error&) { rejected = true; }
    check(rejected && !full.state(1)->previous_hit, "shared listener escaped the small budget");
    check(full.apply(1, plain), "could not shrink the shared listener");
    LayerEventRegistry unrelated;
    check(unrelated.attach(2) && unrelated.apply(2, big), "unrelated publication failed");
    auto previous = small.holder(1)->read();
    const auto revision = small.holder(1)->revision();
    check(small.set_previous_hit(1, true) && full.state(1)->previous_hit &&
          !previous->state.previous_hit, "unrelated listener affected this bank or its snapshot");
    check(small.set_previous_hit(1, true) && small.holder(1)->revision() == revision + 2,
          "repeated hit did not publish");
    LayerEventRegistry next(small);
    check(next.set_previous_hit(1, false) && full.state(1)->previous_hit, "overlay changed live hit");
    const auto publication = next.prepare_publication();
    check(small.set_previous_hit(1, false) && !next.can_commit_publication(publication),
          "stale hit publication accepted");
}

void round_trip() {
    auto files = std::make_shared<IsolatedFileStore>();
    Menu original(files);
    original.add("1.2.1");
    original.add("1.2.inner.3");
    original.add("1.20.1");
    original.event("1.2", "disable");
    original.event("1.2", "enable");
    original.event("1.2", "disable", "rollover");
    original.event("1.2", "enable", "rollover");
    original.command("lyevent", {{"id","1.2"},{"type","click"},{"mode","disable"},{"marker","old"}});
    original.command("lyevent", {{"id","1.2"},{"type","click"},{"mode","disable"},{"marker","current"}});
    original.command("flip");
    const auto expected = original.pixels();
    check(original.game.save_story("buttons.dat").disposition == SlotPublishDisposition::committed,
          "could not save button group");
    const auto data = files->read("save/buttons.dat");
    check(bool(data), "missing archive");
    const auto archive = decode_bow_archive(*data, "BOWS");
    const auto* section = archive.find_section(26);
    check(section != nullptr, "missing BOWS stage");
    const auto blocks = decode_bow_map_string_block_vec_section(*section);
    for (const auto* id : {"1.2", "1.2.1", "1.2.inner", "1.2.inner.3", "1.20.1"}) {
        unsigned count = 0;
        for (const auto& c : blocks.at(id))
            if (c.name == "lyevent" && c.parameters.at("mode") == "disable") {
                check(c.parameters.at("id") == id, "recorded wrong group member");
                check(c.parameters.at("type") == "click" && c.parameters.at("marker") == "current",
                      "disable did not merge or enable did not purge exact member");
                ++count;
            }
        check(count == (std::string(id) == "1.20.1" ? 0u : 1u), "wrong group coverage in BOWS");
    }
    Menu restored(files);
    restored.game.load_story("buttons.dat");
    restored.expect("1.2.1", false, false);
    restored.expect("1.2.inner.3", false, false);
    restored.expect("1.20.1", false, true);
    check(expected == restored.pixels(), "different pixels after BOWS restore");
    restored.event("1.2", "enable");
    restored.command("flip");
    restored.expect("1.2.inner.3", false, true);
    restored.reject_transition = true;
    bool refused = false;
    try {
        restored.command("load", {{"file","buttons.dat"},{"type","1"},{"time","100"}});
    } catch (const std::exception&) { refused = true; }
    check(refused && restored.renders == 1, "transition failure was not exercised");
    restored.expect("1.2.inner.3", false, true);
    restored.expect("1.2.1", true, true);
    check(expected == restored.pixels() && data == files->read("save/buttons.dat"),
          "failed replay changed a picture or save");
}
}
int main() {
    try {
        group_edits();
        rollback_during_group_preparation();
        live_listener_budget();
        round_trip();
        std::cout << "Group event ordering, aliases, archive replay and rollback passed\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
