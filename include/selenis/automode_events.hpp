// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "mode_events.hpp"
#include "wt_commands.hpp"

namespace selenis {
using AutomodeEventResult = ModeEventResult;

// Owns the out Block only. Runtime owns mode/status/icon/wait publication and
// supplies its real protected event dispatcher after those effects are applied.
class OwnedAutomodeEvents {
public:
    OwnedAutomodeEvents();
    OwnedAutomodeEvents(const OwnedAutomodeEvents&) = delete;
    OwnedAutomodeEvents& operator=(const OwnedAutomodeEvents&) = delete;
    void setonautomodeout(const ScriptTag& expanded_block, std::string_view selected_script);
    void delonautomodeout(const ScriptTag& expanded_block);
    // Only a genuine disabled transition requests the consumer. The native
    // caller ignores its bool result; false must not roll mode/status back.
    AutomodeEventResult consume_exit(AutomodeTransition transition,
                                    key_events::EventDispatcher& dispatcher);
    std::optional<ScriptTag> inspect() const;
    std::size_t byte_count() const;
private:
    OwnedModeEvents events_;
};
}
