// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/runtime.hpp"
#include <iostream>
#include <stdexcept>

using namespace selenis;

namespace {
void require(bool value, const char* what) {
    if (!value) throw std::runtime_error(what);
}

void exercise(bool existing, CommandErrorPolicy policy) {
    auto store = std::make_shared<IsolatedFileStore>();
    bool fail = false;
    RuntimeOptions cfg;
    cfg.screen_dimensions = ScreenDimensions{64, 32};
    cfg.reference_command_profile = ReferenceCommandProfile::android_arm64_rev3294;
    cfg.command_error_policy = policy;
    cfg.story_save = [](const SaveIntent&) {};
    auto& story = cfg.story_slots.emplace();
    story.compatibility.parser_id = story.compatibility.parser_version = 1;
    story.compatibility.encoding_id = story.compatibility.encoding_version = 1;
    story.compatibility.resource_collection_sha1.fill(1);
    story.compatibility.parser_configuration_sha1.fill(2);
    story.store = store;
    story.slot_namespace = "save";
    story.write_native_bows = true;
    auto& banks = cfg.variable_persistence.emplace();
    banks.store = store;
    banks.native_directory = "save";
    banks.commit_observer = [&](auto, auto) {
        if (fail) throw std::runtime_error("injected bank failure");
    };
    auto create = [&] {
        return std::make_unique<Runtime>(std::make_shared<HeadlessHost>(),
                                         std::make_shared<MemoryResources>(), cfg);
    };
    auto r = create();
    r->register_program("root.iet", {{"wait", {{"input","1"}}, "root.iet", 7}});
    r->start_script("root.iet");
    r->step_script_frame(0);
    if (existing) {
        r->set_variable("g.progress", std::int32_t{1});
        r->save_persistent_variables(true);
    }
    const auto old_global = store->read("save/saveg.dat");
    const auto old_system = store->read("save/system.dat");
    require(old_global.has_value() == existing && old_system.has_value() == existing, "fixture");
    r->set_variable("g.progress", std::int32_t{2});
    fail = true;
    auto check_partial = [&](const std::string& slot) {
        require(store->contains("save/" + slot), "published slot lost");
        require(store->read("save/saveg.dat") == old_global && store->read("save/system.dat") == old_system,
                "previous banks not preserved");
        const auto& d = r->diagnostics();
        require(d.size() == 1 && d[0].code == "save_global_failed" && d[0].resource == slot
                && d[0].message.find("injected bank failure") != std::string::npos, "lost partial save warning");
        r->clear_diagnostics();
    };
    r->clear_diagnostics();
    r->run(R"(engine:tag{"save", file="save0001.dat"})");
    check_partial("save0001.dat");
    r->dispatch_tag({"save", {{"file","save0002.dat"}}, "root.iet", 8});
    check_partial("save0002.dat");
    const auto result = r->save_story("save0003.dat");
    require(result.disposition == SlotPublishDisposition::committed &&
            result.detail.find("injected bank failure") != std::string::npos, "incorrect C++ save outcome");
    check_partial("save0003.dat");

    fail = false;
    require(r->save_persistent_variables() == VariableCommit::committed, "retry lost dirty state");
    require(store->read("save/saveg.dat") != old_global && store->contains("save/system.dat"),
            "retry did not publish the banks");
    // BOWG stores g.* as text, including values originally supplied as integers.
    auto retry = create();
    require(retry->load_persistent_variables() &&
            retry->peek_variable("g.progress") == ScriptValue{std::string("2")}, "retry did not persist");
    retry.reset();
    r->run(R"(engine:tag{"save", file="save0004.dat"})");
    require(r->diagnostics().empty() && store->contains("save/save0004.dat"), "success produced a warning");
    r.reset();
    auto reopened = create();
    require(reopened->load_persistent_variables(), "reopen failed");
    require(reopened->peek_variable("g.progress") == ScriptValue{std::string("2")}, "normal save did not persist");
}
}

int main() {
    for (bool existing : {false, true}) {
        exercise(existing, CommandErrorPolicy::log_and_return);
        exercise(existing, CommandErrorPolicy::strict);
    }
    std::cout << "save feedback and retry OK\n";
}
