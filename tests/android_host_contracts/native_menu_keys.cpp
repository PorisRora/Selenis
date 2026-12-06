// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/runtime.hpp"
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using namespace selenis;

namespace {
void expect(bool value, const char* why) {
    if (!value) throw std::runtime_error(why);
}
RuntimeOptions observe_saves(std::vector<SaveIntent>& saves) {
    RuntimeOptions options;
    options.story_save = [&saves](const SaveIntent& intent) { saves.push_back(intent); };
    return options;
}
void wait_for_key(Runtime& rt) {
    rt.register_program("story", {{"wait", {{"time", "1000"}, {"input", "1"}}, "story", 1},
                                  {"var", {{"name", "resumed"}, {"data", "yes"}}, "story", 2}});
    rt.start_script("story");
    rt.step_script_frame(1);
    expect(rt.script_status() == 1, "fixture did not enter click wait");
}
void bind_key(Runtime& rt, const char* role) {
    rt.dispatch_tag({"keyconfig", {{"role", role}, {"keys", "72"}}, "story", 1});
}
void no_provider(const std::string& menu, const char* role) {
    auto host = std::make_shared<HeadlessHost>();
    std::vector<SaveIntent> saves;
    Runtime rt(host, nullptr, observe_saves(saves));
    bind_key(rt, role);
    rt.dispatch_tag({menu, {{"allow", "1"}}, "story", 1});
    wait_for_key(rt);
    expect(!saves.empty() && saves.back().trigger == SaveTrigger::story_status, "wait was never persisted");
    rt.run(R"lua(
        seen=0
        engine:tag{'setonpush',key=72,stamp='owned'}
        engine:setEventFilter(function(e,name,p)
            if name=='setonpush' then
                assert(e==engine and p.stamp=='owned')
                seen=seen+1
            end
            return 2
        end)
    )lua");
    rt.report_key_press(72, true);
    rt.step_script_frame(2);
    expect(rt.script_status() == 1 && !rt.project_message_hidden(), "unhandled menu consumed the wait");
    rt.run("assert(seen==1)");
    rt.report_key_press(72, false);
    rt.step_script_frame(3);
    rt.run("assert(seen==1)");
    bool rejected = false;
    try { rt.dispatch_tag({"exec", {{"command", menu}}, "story", 1}); }
    catch (const std::exception&) { rejected = true; }
    expect(rejected && rt.script_status() == 1 && !rt.project_message_hidden(), "explicit exec contract changed");
    bind_key(rt, "0");
    rt.report_key_press(72, true);
    rt.step_script_frame(4);
    rt.run("assert(seen==2)");
    expect(rt.peek_variable("resumed").has_value(), "unhandled menu blocked normal click advance");
}
void direct_input(const std::string& menu, const char* role) {
    auto host = std::make_shared<HeadlessHost>();
    std::vector<SaveIntent> saves;
    Runtime rt(host, nullptr, observe_saves(saves));
    bind_key(rt, role);
    bind_key(rt, "0");
    rt.dispatch_tag({menu, {}, "story", 1});
    wait_for_key(rt);
    rt.report_key_press(72, true);
    rt.step_script_from_input(2);
    expect(rt.peek_variable("resumed").has_value(), "direct input route swallowed unhandled menu key");
}
void installed_hide() {
    auto host = std::make_shared<HeadlessHost>();
    std::vector<SaveIntent> saves;
    auto options = observe_saves(saves);
    options.enable_project_message_hide = true;
    Runtime rt(host, nullptr, options);
    wait_for_key(rt);
    rt.run("engine:tag{'hide',allow=1}; engine:tag{'rclick',allow=1};"
           "engine:tag{'keyconfig',role=1,keys='72'}; engine:tag{'keyconfig',role=3,keys='72'};"
           "engine:tag{'keyconfig',role=4,keys='73'}");
    rt.report_key_press(72,true);
    rt.step_script_frame(2);
    expect(rt.project_message_hidden() && rt.script_status()==5, "registered hide was blocked by unowned rclick");
    rt.report_key_press(72,false);
    rt.report_key_press(73,true);
    rt.step_script_frame(3);
    expect(!rt.project_message_hidden() && rt.script_status()==1, "registered hide failed to restore its wait");
}
}

int main() {
    try {
        no_provider("rclick", "1");
        no_provider("hide", "3");
        direct_input("rclick", "1");
        direct_input("hide", "3");
        installed_hide();
        std::cout << "menu keys, Lua callbacks, explicit exec, direct input and registered hide passed\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
