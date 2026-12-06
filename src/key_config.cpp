// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/key_config.hpp"
#include "selenis/lifecycle_commands.hpp"
#include <exception>
#include <stdexcept>
#include <string_view>

namespace selenis {
namespace {
std::string_view c_prefix(std::string_view value) noexcept {
    return value.substr(0, value.find('\0'));
}
std::set<std::int32_t> parse_keys(std::string_view value) {
    value = c_prefix(value);
    for (const auto byte : value)
        if (static_cast<unsigned char>(byte) >= 0x80)
            throw std::invalid_argument("keyconfig supports only the audited ASCII comma list");
    std::set<std::int32_t> keys;
    for (;;) {
        const auto comma = value.find(',');
        keys.insert(lifecycle_int32_prefix(value.substr(0, comma)));
        if (comma == value.npos) return keys;
        value.remove_prefix(comma + 1);
    }
}
}

KeyConfiguration::KeyConfiguration() : owner_(std::this_thread::get_id()), roles_{
    {0, {138}}, {1, {27, 139}}, {2, {8, 27, 139}}, {3, {8, 154}},
    {4, {8, 27, 138, 139, 140, 143, 151, 152, 153, 154}},
    {5, {151}}, {6, {8, 27, 139}}, {7, {151}}, {8, {153}}, {9, {143}},
    {10, {8, 27, 138, 139, 140, 143, 151, 152, 153, 154}},
    {11, {8, 27, 139, 140, 143, 151, 152, 153, 154}}, {12, {152}},
    {13, {8, 27, 138, 139, 140, 143, 151, 152, 153, 154}}, {14, {140}}
} {}

void KeyConfiguration::require_owner() const {
    if (std::this_thread::get_id() != owner_)
        throw std::logic_error("key configuration requires its construction thread");
}
void KeyConfiguration::require_mutable() const {
    require_owner();
    if (querying_) throw std::logic_error("key configuration mutation during query is unsupported");
}
void KeyConfiguration::validate(const Snapshot& next) const {
    if (next.size() > maximum_roles) throw std::length_error("key configuration role budget exceeded");
    std::size_t count = 0;
    for (const auto& role : next) {
        if (role.second.size() > maximum_bindings - count)
            throw std::length_error("key configuration binding budget exceeded");
        count += role.second.size();
    }
}
KeyConfigResult KeyConfiguration::configure(const ScriptTag& tag) {
    require_mutable();
    if (tag.name != "keyconfig") throw std::invalid_argument("keyconfig requires its actual Block name");
    validate_tag(tag);
    const auto role = tag.parameters.find("role");
    if (role == tag.parameters.end()) return KeyConfigResult::missing_role;
    const auto number = lifecycle_int32_prefix(c_prefix(role->second));
    const auto keys = tag.parameters.find("keys");
    replace(number, keys == tag.parameters.end() ? std::set<std::int32_t>{} : parse_keys(keys->second));
    return KeyConfigResult::applied;
}
void KeyConfiguration::replace(std::int32_t role, const std::set<std::int32_t>& keys) {
    require_mutable();
    auto next = roles_;
    if (keys.empty()) next.erase(role);
    else next.insert_or_assign(role, keys);
    validate(next);
    roles_.swap(next);
}
void KeyConfiguration::assign(std::int32_t role, std::int32_t key) {
    require_mutable();
    auto next = roles_;
    next[role].insert(key);
    validate(next);
    roles_.swap(next);
}
void KeyConfiguration::remove(std::int32_t role) {
    require_mutable();
    roles_.erase(role);
}
std::set<std::int32_t> KeyConfiguration::bindings(std::int32_t role) const {
    require_owner();
    const auto found = roles_.find(role);
    return found == roles_.end() ? std::set<std::int32_t>{} : found->second;
}
KeyConfiguration::Snapshot KeyConfiguration::snapshot() const {
    require_owner();
    return roles_;
}
void KeyConfiguration::restore_snapshot(const Snapshot& snapshot) {
    require_mutable();
    validate(snapshot);
    auto next = snapshot;
    roles_.swap(next);
}
bool KeyConfiguration::can_swap(const KeyConfiguration& other) const noexcept {
    const auto thread = std::this_thread::get_id();
    return thread == owner_ && thread == other.owner_ && !querying_ && !other.querying_;
}
void KeyConfiguration::swap(KeyConfiguration& other) noexcept {
    if (!can_swap(other)) std::terminate();
    roles_.swap(other.roles_);
}
bool KeyConfiguration::query(std::int32_t role, KeyQuery kind, const ConfiguredRawKeyQuery& live_query) const {
    require_owner();
    if (querying_) throw std::logic_error("key configuration queries are not reentrant");
    if (!live_query) throw std::invalid_argument("configured key query requires a real raw input consumer");
    struct Guard {
        bool& active;
        explicit Guard(bool& flag) : active(flag) { active = true; }
        ~Guard() { active = false; }
    } guard(querying_);
    const auto found = roles_.find(role);
    if (found == roles_.end()) return false;
    const auto& keys = found->second;
    // Native special banks both query before the general signed-key set.
    const bool first = keys.count(136) && live_query(136, kind);
    const bool second = keys.count(137) && live_query(137, kind);
    if (first || second) return true;
    for (const auto key : keys)
        if (key != 136 && key != 137 && live_query(key, kind)) return true;
    return false;
}
bool KeyConfiguration::is_decide(std::int32_t role, const ConfiguredRawKeyQuery& query_raw) const {
    return query(role, KeyQuery::decide, query_raw);
}
bool KeyConfiguration::is_down(std::int32_t role, const ConfiguredRawKeyQuery& query_raw) const {
    return query(role, KeyQuery::down, query_raw);
}
}
