// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/key_events.hpp"
#include "selenis/lifecycle_commands.hpp"
#include <exception>
#include <stdexcept>
#include <utility>

namespace selenis::key_events {
namespace {
std::int32_t key_field(const std::map<std::string, std::string>& fields) {
    const auto key = fields.find("key");
    return lifecycle_int32_prefix(key == fields.end() ? std::string_view{} : key->second);
}
}
RawKeyFrame::RawKeyFrame()
    : owner_(std::this_thread::get_id()), touch_keys_{138, 139, 140, 143, 151, 152, 153, 154} {}
void RawKeyFrame::require_owner() const {
    if (std::this_thread::get_id() != owner_) throw std::logic_error("raw key frame requires its construction thread");
}
void RawKeyFrame::set_raw(std::int32_t key, std::uint32_t state) {
    require_owner();
    if (key < 0 || key >= 256 || state > 4) throw std::out_of_range("raw key/state exceeds the private proven domain");
    raw_[static_cast<std::size_t>(key)] = state;
}
void RawKeyFrame::set_touch_keys(const std::set<std::int32_t>& keys) {
    require_owner();
    for (const auto key : keys) if (key < 0 || key >= 256) throw std::out_of_range("touch key exceeds private bounds");
    auto next = keys;
    touch_keys_.swap(next);
}
void RawKeyFrame::override_key(std::int32_t key, std::int32_t status) {
    require_owner();
    if (key < -1 || key >= 320) throw std::out_of_range("override key exceeds private bounds");
    const auto value = (static_cast<std::uint32_t>(status) & 0x3eU) | 1U;
    const auto apply = [status, value](std::uint64_t& slot) {
        slot = status == -1 ? slot & ~std::uint64_t{0x3f} : value;
    };
    if (key == -1) for (auto& slot : overrides_) apply(slot);
    else apply(overrides_[static_cast<std::size_t>(key)]);
}
void RawKeyFrame::clear_frame_overrides() {
    require_owner();
    for (auto& slot : overrides_) slot &= ~std::uint64_t{0x3f};
}
bool RawKeyFrame::local_query(std::int32_t key, bool decide) const {
    if (key < 0 || key >= 320) return false;
    const auto overlay = overrides_[static_cast<std::size_t>(key)];
    if (overlay & 0x3fU) return (overlay & (decide ? 0x20U : 0x02U)) != 0;
    if (key >= 256) return false;
    const auto state = raw_[static_cast<std::size_t>(key)];
    return decide ? state == (touch_keys_.count(key) ? 4U : 1U) : (state & ~2U) == 1U;
}
bool RawKeyFrame::is_push(std::int32_t key) const {
    require_owner();
    return local_query(key, false) || (key == 1 && local_query(138, false));
}
bool RawKeyFrame::is_decide(std::int32_t key) const {
    require_owner();
    return local_query(key, true) || (key == 1 && local_query(138, true));
}
OwnedKeyEvents::OwnedKeyEvents() : owner_(std::this_thread::get_id()) {}
void OwnedKeyEvents::require_owner() const {
    if (std::this_thread::get_id() != owner_) throw std::logic_error("key event registry requires its construction thread");
}
void OwnedKeyEvents::require_mutable() const {
    require_owner();
    if (pumping_) throw std::logic_error("key event registry mutation during dispatch is unsupported");
}
std::map<std::int32_t, OwnedKeyEvents::Entry>& OwnedKeyEvents::entries(Bank bank) {
    return bank == Bank::decide ? decide_ : push_;
}
const std::map<std::int32_t, OwnedKeyEvents::Entry>& OwnedKeyEvents::entries(Bank bank) const {
    return bank == Bank::decide ? decide_ : push_;
}
void OwnedKeyEvents::setonpush(const ScriptTag& block) {
    require_mutable();
    if (block.name != "setonpush") throw std::invalid_argument("setonpush requires its actual Block name");
    ScriptTag owned = block;
    owned.parameters.try_emplace("key", "");
    const auto bytes = validate_tag(owned);
    const auto key = key_field(owned.parameters);
    const auto repeat = block.parameters.find("keyrepeat");
    auto& bank = entries(repeat == block.parameters.end() || repeat->second == "0" ? Bank::decide : Bank::push);
    const auto old = bank.find(key);
    const auto old_bytes = old == bank.end() ? 0 : old->second.bytes;
    if ((old == bank.end() && decide_.size() + push_.size() == maximum_entries)
        || bytes > maximum_bytes - (bytes_ - old_bytes)) throw std::length_error("key event registry budget exceeded");
    Entry next{std::move(owned), bytes};
    bank.insert_or_assign(key, std::move(next));
    bytes_ = bytes_ - old_bytes + bytes;
}
void OwnedKeyEvents::delonpush(const std::map<std::string, std::string>& fields) {
    require_mutable();
    const auto key = key_field(fields);
    for (auto* bank : {&decide_, &push_}) {
        const auto found = bank->find(key);
        if (found != bank->end()) { bytes_ -= found->second.bytes; bank->erase(found); }
    }
}
PumpResult OwnedKeyEvents::pump(const KeyEventInput& input, EventDispatcher& dispatcher) {
    require_owner(); input.require_owner();
    if (pumping_) throw std::logic_error("key event dispatch is not reentrant");
    pumping_ = true;
    struct Reset { bool& flag; ~Reset() { flag = false; } } reset{pumping_};
    for (const auto bank : {Bank::decide, Bank::push}) {
        for (const auto& item : entries(bank)) {
            const auto triggered = bank == Bank::decide ? input.is_decide(item.first) : input.is_push(item.first);
            if (triggered) {
                const ScriptTag dispatch_snapshot = item.second.block;
                if (!dispatcher.dispatch_event(dispatch_snapshot)) return PumpResult::dispatch_stopped;
            }
        }
    }
    return PumpResult::completed;
}
KeyEventRegistrySnapshot OwnedKeyEvents::snapshot() const {
    require_owner();
    KeyEventRegistrySnapshot result;
    for (const auto& item : decide_) result.decide.emplace(item.first, item.second.block);
    for (const auto& item : push_) result.push.emplace(item.first, item.second.block);
    return result;
}
void OwnedKeyEvents::restore(const KeyEventRegistrySnapshot& snapshot) {
    require_mutable();
    if (snapshot.decide.size() > maximum_entries
        || snapshot.push.size() > maximum_entries - snapshot.decide.size())
        throw std::length_error("restored key event registry exceeds entry budget");
    std::map<std::int32_t, Entry> decide, push;
    std::size_t bytes = 0;
    const auto copy = [&](const auto& source, auto& destination, Bank expected) {
        for (const auto& item : source) {
            const auto& block = item.second;
            if (block.name != "setonpush" || key_field(block.parameters) != item.first)
                throw std::invalid_argument("restored key event key/Block mismatch");
            const auto repeat = block.parameters.find("keyrepeat");
            const auto actual = repeat == block.parameters.end() || repeat->second == "0" ? Bank::decide : Bank::push;
            if (actual != expected) throw std::invalid_argument("restored key event bank/Block mismatch");
            const auto size = validate_tag(block);
            if (size > maximum_bytes - bytes) throw std::length_error("restored key event registry exceeds byte budget");
            destination.emplace(item.first, Entry{block, size}); bytes += size;
        }
    };
    copy(snapshot.decide, decide, Bank::decide); copy(snapshot.push, push, Bank::push);
    decide_.swap(decide); push_.swap(push); bytes_ = bytes;
}
bool OwnedKeyEvents::can_swap(const OwnedKeyEvents& other) const noexcept {
    return owner_ == other.owner_ && owner_ == std::this_thread::get_id()
        && !pumping_ && !other.pumping_;
}
void OwnedKeyEvents::swap(OwnedKeyEvents& other) noexcept {
    if (!can_swap(other)) std::terminate();
    decide_.swap(other.decide_);
    push_.swap(other.push_);
    std::swap(bytes_, other.bytes_);
}
std::size_t OwnedKeyEvents::size(Bank bank) const { require_owner(); return entries(bank).size(); }
std::size_t OwnedKeyEvents::byte_count() const { require_owner(); return bytes_; }
ScriptTag OwnedKeyEvents::inspect(Bank bank, std::int32_t key) const { require_owner(); return entries(bank).at(key).block; }
}
