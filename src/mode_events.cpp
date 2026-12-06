// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/mode_events.hpp"
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace selenis {
namespace {
constexpr std::array<std::string_view, 10> set_names{
    "setonautomodein", "setonautomodeout", "setoncommandskipin", "setoncommandskipout",
    "setoncontrolskipin", "setoncontrolskipout", "setonhidein", "setonhideout",
    "setonbacklogin", "setonbacklogout"};
constexpr std::array<std::string_view, 10> delete_names{
    "delonautomodein", "delonautomodeout", "deloncommandskipin", "deloncommandskipout",
    "deloncontrolskipin", "deloncontrolskipout", "delonhidein", "delonhideout",
    "delonbacklogin", "delonbacklogout"};
std::size_t index(ModeEventSlot slot) {
    const auto value = static_cast<std::size_t>(slot);
    if (value >= set_names.size()) throw std::invalid_argument("invalid mode event slot");
    return value;
}
}
OwnedModeEvents::OwnedModeEvents() : owner_(std::this_thread::get_id()) {}
void OwnedModeEvents::require_owner() const {
    if (std::this_thread::get_id() != owner_)
        throw std::logic_error("mode event registry requires its construction thread");
}
bool OwnedModeEvents::handles(std::string_view command) const noexcept {
    for (std::size_t i = 0; i < set_names.size(); ++i)
        if (command == set_names[i] || command == delete_names[i]) return true;
    return false;
}
void OwnedModeEvents::apply(const ScriptTag& block, std::string_view selected_script) {
    require_owner();
    std::size_t selected = set_names.size();
    bool erase = false;
    for (std::size_t i = 0; i < set_names.size(); ++i) {
        if (block.name == set_names[i]) { selected = i; break; }
        if (block.name == delete_names[i]) { selected = i; erase = true; break; }
    }
    if (selected == set_names.size()) throw std::invalid_argument("unsupported mode event registration command");
    validate_tag(block);
    if (erase) { blocks_[selected].reset(); bytes_[selected] = 0; return; }
    auto staged = block;
    if (staged.parameters.count("label") && !staged.parameters.count("file"))
        staged.parameters.emplace("file", selected_script);
    const auto bytes = validate_tag(staged);
    static_assert(std::is_nothrow_move_constructible_v<ScriptTag>
                  && std::is_nothrow_move_assignable_v<ScriptTag>);
    blocks_[selected] = std::move(staged);
    bytes_[selected] = bytes;
}
ModeEventResult OwnedModeEvents::consume(ModeEventKind kind, bool previous, bool current,
                                        key_events::EventDispatcher& dispatcher) {
    require_owner();
    std::size_t first;
    switch (kind) {
    case ModeEventKind::automode: first = 0; break;
    case ModeEventKind::command_skip: first = 2; break;
    case ModeEventKind::control_skip: first = 4; break;
    case ModeEventKind::hide: first = 6; break;
    case ModeEventKind::backlog: first = 8; break;
    default: throw std::invalid_argument("invalid mode event kind");
    }
    if (previous == current) return ModeEventResult::not_requested;
    if (dispatching_) throw std::logic_error("mode event dispatch is not reentrant");
    const auto& block = blocks_[first + (current ? 0 : 1)];
    if (!block) return ModeEventResult::unregistered;
    const auto snapshot = *block;
    dispatching_ = true;
    struct Reset { bool& value; ~Reset() { value = false; } } reset{dispatching_};
    return dispatcher.dispatch_event(snapshot) ? ModeEventResult::returned_true : ModeEventResult::returned_false;
}
std::optional<ScriptTag> OwnedModeEvents::inspect(ModeEventSlot slot) const {
    require_owner(); return blocks_[index(slot)];
}
std::size_t OwnedModeEvents::byte_count() const {
    require_owner();
    std::size_t total = 0;
    for (const auto value : bytes_) total += value;
    return total;
}
ModeEventSnapshot OwnedModeEvents::snapshot() const {
    require_owner();
    if (dispatching_) throw std::logic_error("mode snapshot during notification is unsupported");
    return {blocks_};
}
void OwnedModeEvents::restore_snapshot(const ModeEventSnapshot& snapshot) {
    require_owner();
    if (dispatching_) throw std::logic_error("mode restore during notification is unsupported");
    OwnedModeEvents candidate;
    for (std::size_t slot = 0; slot < set_names.size(); ++slot) {
        if (!snapshot.blocks[slot]) continue;
        const auto& block = *snapshot.blocks[slot];
        if (block.name != set_names[slot])
            throw std::invalid_argument("mode snapshot block/slot differs");
        candidate.bytes_[slot] = validate_tag(block);
        candidate.blocks_[slot] = block;
    }
    swap(candidate);
}
void OwnedModeEvents::swap(OwnedModeEvents& other) noexcept {
    blocks_.swap(other.blocks_); bytes_.swap(other.bytes_);
}
}
