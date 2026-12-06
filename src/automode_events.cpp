// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/automode_events.hpp"
#include <stdexcept>

namespace selenis {
OwnedAutomodeEvents::OwnedAutomodeEvents() = default;
void OwnedAutomodeEvents::setonautomodeout(const ScriptTag& block, std::string_view selected_script) {
    if (block.name != "setonautomodeout")
        throw std::invalid_argument("automode-out registration requires its actual Block name");
    events_.apply(block, selected_script);
}
void OwnedAutomodeEvents::delonautomodeout(const ScriptTag& block) {
    if (block.name != "delonautomodeout")
        throw std::invalid_argument("automode-out deletion requires its actual Block name");
    events_.apply(block, {});
}
AutomodeEventResult OwnedAutomodeEvents::consume_exit(AutomodeTransition transition,
                                                     key_events::EventDispatcher& dispatcher) {
    switch (transition) {
    case AutomodeTransition::unchanged:
    case AutomodeTransition::enabled:
        return events_.consume(ModeEventKind::automode, false, false, dispatcher);
    case AutomodeTransition::disabled:
        return events_.consume(ModeEventKind::automode, true, false, dispatcher);
    default: throw std::invalid_argument("invalid automode transition");
    }
}
std::optional<ScriptTag> OwnedAutomodeEvents::inspect() const {
    return events_.inspect(ModeEventSlot::automode_out);
}
std::size_t OwnedAutomodeEvents::byte_count() const { return events_.byte_count(); }
}
