// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/runtime.hpp"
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

int main() {
    try {
        ordinary_argument_and_missing_target_logs();
        real_target_and_wait_consumer(); click_wait_and_invalid_clock_are_preserved();
        utf8_labels_reach_lua_debug_target_and_recover();
        std::cout << "{\"scope\":\"synthetic_debug_skip_runtime_cpp\",\"native_checks\":" << checks
                  << ",\"embedded_lua_assertions\":\"passed\",\"native_engine_executed\":false,\"game_executed\":false,\"completion_reconstruction\":true}\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
