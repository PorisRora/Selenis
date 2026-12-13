// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/runtime.hpp"
#include "selenis/game_inspection.hpp"
#include "selenis/system_configuration.hpp"
#include "message_envelope_refresh.hpp"
#include "startup_validation.hpp"
#include <map>
#include <stdexcept>
#include <string>

namespace {
using namespace selenis;
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
void inspect(const std::string& section, const std::string& entry, const std::string& reason) {
    const auto ini = std::string("[") + (section == "ANDROID" ? "WINDOWS" : "ANDROID") +
        "]\nNO_SAVE=1\nDEBUG_LEVEL=8\n[" + section + "]\nWIDTH=800\nHEIGHT=600\nBOOT=main.iet\n" + entry + "\n";
    auto files = std::make_shared<MemoryResources>(
        std::map<std::string, std::string>{{"system.ini",ini},{"main.iet","[wait input=\"1\"]\n"}});
    RuntimeOptions options;
    auto& config = options.system_configuration.emplace();
    config.profile = SystemConfigurationProfile::embedding_section;
    config.source_encoding = SystemIniSourceEncoding::utf8;
    config.section = section;
    options.stage_side_cut_supported = true;
    const auto parsed = read_system_configuration(*files, config);
    check(inspect_android_game(*files, "main.iet", 1).can_launch, "resources alone should be present");
    const auto report = inspect_android_launch(*files, "main.iet", 1, parsed.configuration);
    check(report.can_launch == reason.empty(), "preflight verdict mismatch");
    check(report.pack_count==1 && report.entry && *report.entry=="main.iet", "preflight lost its mount");
    if (!reason.empty()) {
        check(report.status=="blocked_startup_configuration" && report.reason_code==reason, "wrong configuration diagnosis");
        check(report.detail.find(entry.substr(0,entry.find('=')))!=std::string::npos, "missing option name");
        const auto missing=inspect_android_launch(*files,"missing.iet",1,parsed.configuration);
        check(!missing.can_launch && missing.reason_code=="MISSING_ENTRY","lost missing BOOT precedence");
    }
    bool started = false;
    try {
        Runtime runtime(std::make_shared<HeadlessHost>(), files, options);
        started = true;
    } catch (const std::logic_error& error) {
        const auto issue = detail::startup_issue(parsed.configuration,true);
        check(issue.message && std::string(error.what()) == issue.message, "unexpected startup rejection");
        check(bool(dynamic_cast<const std::invalid_argument*>(&error)) == !issue.missing_consumer, "exception class changed");
    }
    check(started==report.can_launch, "runtime and Android inspection disagree");
}
void bounded_diagnostics() {
    Runtime runtime(std::make_shared<HeadlessHost>(), std::make_shared<MemoryResources>());
    runtime.run("for i = 1, 131 do engine:include(false) end");
    check(runtime.diagnostics().size() == 128 && runtime.dropped_diagnostics() == 3,
          "overflow did not retain the number of omitted reports");
    runtime.clear_diagnostics();
    check(runtime.diagnostics().empty() && runtime.dropped_diagnostics() == 0,
          "old reports leaked into the next frame");
    runtime.run("engine:include(false)");
    check(runtime.diagnostics().size() == 1 && runtime.diagnostics()[0].code == "invalid_argument",
          "diagnostics did not resume after clearing the buffer");
}
void rejected_envelope() {
    detail::MessageEnvelopeRefresh refresh;
    Scene scene;
    SceneNode node;
    node.kind = SceneNodeKind::solid;
    node.bounds = {0,0,12,10};
    scene.create(1,node);
    int warnings=0,updates=0;
    bool valid=true;
    const auto report=[&](std::string_view reason) noexcept {
        ++warnings; valid &= !reason.empty() && reason.size() <= 256;
    };
    for (int frame=0;frame<20;++frame) {
        refresh.begin_pass();
        refresh.update([&] { ++updates; scene.update(99,node); },report);
        refresh.update([&] { ++updates; scene.update(1,node); },report);
        refresh.end_pass();
    }
    check(valid && updates==40 && warnings==1 && scene.contains(1), "rejected update was dropped or spammed");
    refresh.begin_pass(); refresh.end_pass();
    refresh.begin_pass(); refresh.update([]{throw 4;},report); refresh.end_pass();
    check(valid && warnings==2,"missing warning after recovery");
}
}
int main() {
    for (const std::string s:{"ANDROID","WINDOWS"}) {
        inspect(s,"","");
        inspect(s,"SIDECUT=1\nDEBUG_LEVEL=3\nDEBUG_MODE=1","");
        for (const auto* field:{"SIDE_PICTURE=frame.png","POWER_SAVING=1","NO_SAVE=1"})
            inspect(s,field,"UNSUPPORTED_STARTUP_OPTION");
        for (const auto* field:{"DEBUG_LEVEL=4","DEBUG_MODE=2","FONT_CACHE_SIZE=0","SURFACE_CACHE_SIZE=-1"})
            inspect(s,field,"INVALID_STARTUP_OPTION");
    }
    rejected_envelope();
    bounded_diagnostics();
}
