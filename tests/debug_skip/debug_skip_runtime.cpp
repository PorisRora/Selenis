// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/runtime.hpp"
#include "selenis/cpu_renderer.hpp"
#include <iostream>
#include <stdexcept>
using namespace selenis;
namespace {
int checks = 0;
void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
    ++checks;
}
template<class Function> void rejects(Function function, const char* message) {
    bool failed = false;
    try { function(); } catch (const std::exception&) { failed = true; }
    check(failed, message);
}
void ordinary_argument_and_missing_target_logs() {
    Runtime runtime(std::make_shared<HeadlessHost>());
    runtime.register_program("logs", {{"wait", {{"time", "10"}}, "logs.iet", 1}}, {{"end", 1}});
    runtime.start_script("logs");
    runtime.run(R"lua(
        engine:setLogFilter(function() error('debugSkip direct log entered tag LogFilter') end)
        engine:debugSkip{index=1}
        assert(select('#',engine:debugSkip(false))==0)
        assert(selenis.info().debug_skip_target==1)
        assert(select('#',engine:debugSkip{line=99,label='missing'})==0)
        assert(selenis.info().debug_skip_target==1)
    )lua", "@debugskip-normal-log.lua");
    check(runtime.logs().size()==2 && runtime.logs()[0].level==1 && runtime.logs()[1].level==1,
          "ordinary debugSkip error branches did not reach the direct level-1 log consumer");
    check(runtime.script_position().index==0 && runtime.script_status()==0 && runtime.pending_commands()==0,
          "debugSkip log return changed the caret, status or FIFO");
    runtime.run("engine:debugSkip{index=0}; assert(selenis.info().debug_skip_target==0)");
}
void real_target_and_wait_consumer() {
    Runtime runtime(std::make_shared<HeadlessHost>());
    runtime.run("assert(select('#',engine:debugSkip{index=0})==0); assert(selenis.info().debug_skip_target==0)");
    runtime.register_program("owned", {
        {"wait", {{"time","100"}}, "owned.iet", 10},
        {"var", {{"name","consumed"},{"data","yes"}}, "owned.iet", 11},
        {"wait", {{"time","100"}}, "owned.iet", 12},
        {"var", {{"name","after"},{"data","no"}}, "owned.iet", 13}}, {{"target",3}});
    runtime.start_script("owned");
    runtime.run(R"lua(
        completed=0
        function completion(e, ...) assert(e==engine and select('#',...)==0 and selenis.info().debug_skip_target==0); completed=completed+1; return 7 end
        engine:setEventHandler{onDebugSkipOut='completion'}
        engine:debugSkip{index=3.9,line=10,label='target'}
        assert(selenis.info().debug_skip_target==3)
        engine:debugSkip{line=99,label='missing'}
        assert(selenis.info().debug_skip_target==3)
        engine:debugSkip{index=99999}; assert(selenis.info().debug_skip_target==99999)
        engine:debugSkip{label='target'}; engine:debugSkip{line=-2}
        assert(selenis.info().debug_skip_target==3)
    )lua");
    runtime.clear_diagnostics();
    runtime.step_script(0);
    check(runtime.peek_variable("consumed") == ScriptValue(std::string("yes"))
          && !runtime.peek_variable("after") && runtime.script_position().index==3
          && runtime.script_status()==0, "skip did not consume before-target waits or stop at reached wait");
    runtime.run("assert(completed==1 and selenis.info().debug_skip_target==0)");
    runtime.run("engine:debugSkip{label='target'}; assert(selenis.info().debug_skip_target==3)");
    runtime.run("engine:debugSkip{line=10}; assert(selenis.info().debug_skip_target==0)");
    check(runtime.step_script(101).finished && runtime.peek_variable("after").has_value(),
          "disabled skip could not resume ordinary timer consumption");
}
void click_wait_and_invalid_clock_are_preserved() {
    Runtime runtime(std::make_shared<HeadlessHost>());
    runtime.register_program("click", {
        {"wait", {{"time","10"},{"input","1"}}, "click.iet", 1},
        {"wait", {{"time","10"}}, "click.iet", 2},
        {"var", {{"name","after"},{"data","yes"}}, "click.iet", 3}});
    runtime.start_script("click");
    runtime.run("engine:debugSkip{index=3}; assert(selenis.methodInfo('engine','debugSkip').implemented_subset)");
    check(runtime.step_script(5).waiting && runtime.script_status()==1 && runtime.script_position().index==1,
          "before-target click wait silently released");
    rejects([&] { runtime.step_script(4); }, "decreasing clock accepted with active skip");
    runtime.run("assert(selenis.info().debug_skip_target==3)");
    check(runtime.script_status()==1 && runtime.script_deadline()==15,
          "clock rejection changed native-shaped skip state");
    check(runtime.step_script(5,true).finished && runtime.peek_variable("after").has_value(),
          "state0 compared targets or skip discarded real blocks");
    runtime.run("assert(selenis.info().debug_skip_target==3); engine:debugSkip{index=0}");
}
}
void utf8_labels_reach_lua_debug_target_and_recover() {
    Runtime runtime(std::make_shared<HeadlessHost>());
    const std::string label = u8"\u76ee\u6a19";
    runtime.register_program("unicode", {{"var", {{"name", "after"}, {"data", "yes"}}, "owned", 1}},
                             {{label, 1}});
    runtime.start_script("unicode");
    runtime.run("engine:debugSkip{label='" + label + "'}; assert(selenis.info().debug_skip_target==1); "
                "assert(not pcall(engine.debugSkip,engine,{label=string.char(237,160,128)})); "
                "assert(selenis.info().debug_skip_target==1); engine:debugSkip{index=0}");
    check(runtime.step_script(1).finished && runtime.peek_variable("after") == ScriptValue(std::string("yes")),
          "UTF-8 debug target error leaked guards or changed subsequent execution");
}

void buffered_debug_skip_keeps_current_until_on_debug_skip_out_trans() {
    auto host = std::make_shared<HeadlessHost>();
    RuntimeOptions options;
    options.screen_dimensions = ScreenDimensions{64, 32};
    options.reference_command_profile = ReferenceCommandProfile::android_arm64_rev3294;
    options.story_save = [](const SaveIntent&) {};
    Runtime runtime(host, nullptr, std::move(options));
    runtime.register_program("quickjump", {
        {"calllua", {{"function", "place_fg"}}, "quickjump.iet", 1},
        {"wait", {{"time", "10"}}, "quickjump.iet", 2},
        {"wait", {{"input", "1"}}, "quickjump.iet", 3},
    });
    runtime.start_script("quickjump");
    runtime.run(R"lua(
        placed_width = -1
        rebuilt_width = -1
        engine:tag{"lyc", id="zzx", width="64", height="32", color="FF000000"}
        engine:tag{"flip"}
        engine:tag{"lydel", id="zzx"}
        function place_fg(e)
            e:tag{"lyc", id="1.1.0.10.1", width="32", height="16", color="FFFF0000"}
            e:tag{"var", name="t.li", system="get_layer_info", style="map", id="1.1.0.10.1"}
            placed_width = tonumber(e:var("t.li.width"))
            e:tag{"lyprop", id="1.1.0.10.1", left=tostring(32 - placed_width / 2), top="8"}
        end
        function on_skip_out(e)
            e:tag{"var", name="t.li", system="get_layer_info", style="map", id="1.1.0.10.1"}
            rebuilt_width = tonumber(e:var("t.li.width"))
            e:tag{"lyprop", id="1.1.0.10.1", left=tostring(32 - rebuilt_width / 2), top="8"}
        end
        engine:setEventHandler{onDebugSkipOut="on_skip_out"}
        engine:debugSkip{index=2}
    )lua", "@quickjump.lua");

    host->set_milliseconds(0);
    runtime.step_script(0);
    runtime.run("assert(placed_width == 0 and rebuilt_width == 32 and selenis.info().debug_skip_target == 0)");
    check(runtime.layer_publication_status().pending,
          "debugSkip reconstruction prematurely published NEXT to CURRENT before onDebugSkipOut");

    const auto px_at = [](const std::vector<unsigned char>& pixels, unsigned x, unsigned y) -> unsigned {
        return pixels[4 * (y * 64 + x)];
    };
    const auto before_trans = render_cpu(runtime.draw_list(64, 32)).pixels;
    check(px_at(before_trans, 32, 16) == 0 && px_at(before_trans, 56, 16) == 0,
          "CURRENT leaked un-centered right-edge layer before onDebugSkipOut trans");

    runtime.dispatch_tag({"trans", {{"type", "1"}, {"time", "200"}}, "quickjump.iet", 4});
    host->set_milliseconds(10);
    runtime.step_script_frame(10);
    host->set_milliseconds(110);
    runtime.step_script_frame(110);
    const auto mid_trans = render_cpu(runtime.draw_list(64, 32)).pixels;
    check(px_at(mid_trans, 32, 16) >= 80 && px_at(mid_trans, 32, 16) <= 180,
          "mid-transition centered sprite did not crossfade in from black");
    check(px_at(mid_trans, 56, 16) == 0,
          "mid-transition leaked right-edge ghost from pre-fixup debugSkip layer");

    host->set_milliseconds(250);
    runtime.step_script_frame(250);
    const auto after_trans = render_cpu(runtime.draw_list(64, 32)).pixels;
    check(!runtime.layer_publication_status().transition_active,
          "transition did not finish after duration elapsed");
    check(px_at(after_trans, 32, 16) == 255 && px_at(after_trans, 56, 16) == 0,
          "post-transition frame did not settle on centered sprite");
}

int main() {
    try {
        ordinary_argument_and_missing_target_logs();
        real_target_and_wait_consumer(); click_wait_and_invalid_clock_are_preserved();
        utf8_labels_reach_lua_debug_target_and_recover();
        buffered_debug_skip_keeps_current_until_on_debug_skip_out_trans();
        std::cout << "{\"scope\":\"synthetic_debug_skip_runtime_cpp\",\"native_checks\":" << checks
                  << ",\"embedded_lua_assertions\":\"passed\",\"native_engine_executed\":false,\"game_executed\":false,\"completion_reconstruction\":true}\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
