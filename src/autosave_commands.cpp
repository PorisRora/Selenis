// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/autosave_commands.hpp"
#include <stdexcept>

namespace selenis {
namespace {
void validate_source(const std::string& source, std::int32_t line) {
    if (source.size() > maximum_save_source_bytes || source.find('\0') != source.npos || line < -1)
        throw std::invalid_argument("invalid autosave project source/line");
}

void validate_field(const std::string& value) {
    if (value.size() > maximum_autosave_field_bytes)
        throw std::length_error("autosave consumed field exceeds project 16-KiB bound");
}

void validate_trigger(SaveTrigger trigger) {
    switch (trigger) {
    case SaveTrigger::story_status:
    case SaveTrigger::termination:
    case SaveTrigger::explicit_save:
        return;
    }
    throw std::invalid_argument("invalid save intent trigger");
}
}

bool AutosavePolicy::apply(const ScriptTag& tag) {
    if (tag.name != "autosave") throw std::invalid_argument("expected native autosave tag");
    validate_source(tag.source, tag.line);
    const auto allow = tag.parameters.find("allow");
    if (allow == tag.parameters.end()) return false;
    validate_field(allow->second);
    const auto& value = allow->second;
    if (value.size() != 1 || value[0] < '0' || value[0] > '2') return false;
    const auto next = static_cast<std::int32_t>(value[0] - '0');
    const bool changed = next != mode_;
    mode_ = next;
    return changed;
}

SaveIntent resolve_save_intent(const AutosavePolicy& policy, SaveTrigger trigger,
                              const ScriptTag& tag) {
    validate_trigger(trigger);
    validate_source(tag.source, tag.line);
    if (trigger == SaveTrigger::explicit_save && tag.name != "save")
        throw std::invalid_argument("explicit save requires native save tag");
    SaveIntent intent;
    intent.trigger = trigger;
    intent.autosave_mode = policy.mode();
    intent.source = tag.source;
    intent.line = tag.line;
    switch (trigger) {
    case SaveTrigger::story_status:
        if (policy.mode() == 2) intent.file = "autosave.dat";
        break;
    case SaveTrigger::termination:
        if (policy.mode() != 0) intent.file = "autosave.dat";
        intent.native_first_flag = true;
        intent.native_second_flag = true;
        break;
    case SaveTrigger::explicit_save: {
        const auto file = tag.parameters.find("file");
        if (file != tag.parameters.end()) {
            validate_field(file->second);
            intent.file = file->second;
        }
        intent.native_first_flag = true;
        intent.native_second_flag = true;
        break;
    }
    }
    return intent;
}

void dispatch_save_intent(const SaveIntent& intent, const SaveIntentCallback& callback) {
    if (!callback) throw std::invalid_argument("save intent requires an explicit host consumer");
    validate_trigger(intent.trigger);
    if (intent.autosave_mode < 0 || intent.autosave_mode > 2)
        throw std::invalid_argument("save intent mode exceeds project three-state domain");
    validate_source(intent.source, intent.line);
    validate_field(intent.file);
    callback(intent);
}
}
