// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/window_events.hpp"
#include "selenis/lifecycle_commands.hpp"
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace selenis {
OwnedWindowEvents::OwnedWindowEvents() : owner_(std::this_thread::get_id()) {}
void OwnedWindowEvents::require_owner() const {
    if (owner_ != std::this_thread::get_id())
        throw std::logic_error("window event registry requires its construction thread");
}
void OwnedWindowEvents::require_mutable() const {
    require_owner();
    if (consuming_) throw std::logic_error("window event registry mutation during notification is unsupported");
}
bool OwnedWindowEvents::handles(std::string_view command) const noexcept {
    return command == "setonwindowbutton" || command == "delonwindowbutton";
}
void OwnedWindowEvents::apply(const ScriptTag& block, std::string_view selected_script) {
    require_mutable();
    if (!handles(block.name)) throw std::invalid_argument("unsupported window event registration command");
    validate_tag(block);
    const auto button = block.parameters.find("button");
    const bool keyed = button != block.parameters.end();
    const auto key = keyed ? lifecycle_int32_prefix(button->second) : 0;
    const auto found = keyed_.find(key);
    const auto* old = keyed ? (found == keyed_.end() ? nullptr : &found->second)
                            : (default_ ? &*default_ : nullptr);
    if (block.name == "delonwindowbutton") {
        if (old) {
            bytes_ -= old->bytes;
            if (keyed) keyed_.erase(found);
            else default_.reset();
        }
        return;
    }
    auto staged = block;
    if (staged.parameters.count("label") && !staged.parameters.count("file"))
        staged.parameters.emplace("file", selected_script);
    const auto bytes = validate_tag(staged);
    const auto retained = bytes_ - (old ? old->bytes : 0);
    if ((!old && size() >= maximum_entries) || bytes > maximum_bytes - retained)
        throw std::length_error("window event registry count/byte budget exceeded");
    Entry next{std::move(staged), bytes};
    static_assert(std::is_nothrow_move_constructible_v<Entry> && std::is_nothrow_move_assignable_v<Entry>);
    if (keyed) keyed_.insert_or_assign(key, std::move(next));
    else default_ = std::move(next);
    bytes_ = retained + bytes;
}
WindowNotificationResult OwnedWindowEvents::consume(WindowAction action, key_events::EventDispatcher& dispatcher) {
    require_owner();
    if (consuming_) throw std::logic_error("window event notification is not reentrant");
    switch (action) {
    case WindowAction::close: case WindowAction::maximize: case WindowAction::minimize: break;
    default: return WindowNotificationResult::unsupported;
    }
    const auto found = keyed_.find(static_cast<std::int32_t>(action));
    const auto* selected = found == keyed_.end() ? (default_ ? &*default_ : nullptr) : &found->second;
    if (!selected) return WindowNotificationResult::pass_through;
    const auto snapshot = selected->block;
    consuming_ = true;
    struct Reset { bool& value; ~Reset() { value = false; } } reset{consuming_};
    return dispatcher.dispatch_event(snapshot) ? WindowNotificationResult::pass_through
                                             : WindowNotificationResult::consumed;
}
std::optional<ScriptTag> OwnedWindowEvents::inspect(std::optional<std::int32_t> button) const {
    require_owner();
    if (!button) return default_ ? std::optional<ScriptTag>(default_->block) : std::nullopt;
    const auto found = keyed_.find(*button);
    return found == keyed_.end() ? std::nullopt : std::optional<ScriptTag>(found->second.block);
}
std::size_t OwnedWindowEvents::size() const { require_owner(); return keyed_.size() + (default_ ? 1 : 0); }
std::size_t OwnedWindowEvents::byte_count() const { require_owner(); return bytes_; }
WindowEventSnapshot OwnedWindowEvents::snapshot() const {
    require_owner();
    if (consuming_) throw std::logic_error("window snapshot during notification is unsupported");
    WindowEventSnapshot result;
    if (default_) result.default_block = default_->block;
    for (const auto& item : keyed_) result.keyed.emplace(item.first, item.second.block);
    return result;
}
void OwnedWindowEvents::restore_snapshot(const WindowEventSnapshot& snapshot) {
    require_mutable();
    if (snapshot.keyed.size() + bool(snapshot.default_block) > maximum_entries)
        throw std::length_error("window snapshot entry budget exceeded");
    OwnedWindowEvents candidate;
    const auto prepare = [&candidate](const ScriptTag& block, std::optional<std::int32_t> key) {
        if (block.name != "setonwindowbutton")
            throw std::invalid_argument("window snapshot has a nonregistration block");
        const auto button = block.parameters.find("button");
        if (bool(key) != (button != block.parameters.end())
            || (key && lifecycle_int32_prefix(button->second) != *key))
            throw std::invalid_argument("window snapshot block/key differs");
        const auto bytes = validate_tag(block);
        if (bytes > maximum_bytes - candidate.bytes_)
            throw std::length_error("window snapshot payload budget exceeded");
        candidate.bytes_ += bytes;
        return Entry{block, bytes};
    };
    if (snapshot.default_block) candidate.default_ = prepare(*snapshot.default_block, {});
    for (const auto& item : snapshot.keyed) candidate.keyed_.emplace(item.first, prepare(item.second, item.first));
    swap(candidate);
}
void OwnedWindowEvents::swap(OwnedWindowEvents& other) noexcept {
    default_.swap(other.default_); keyed_.swap(other.keyed_); std::swap(bytes_, other.bytes_);
}
}
