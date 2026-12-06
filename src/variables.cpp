// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/variables.hpp"
#include "variant_numeric.hpp"
#include <charconv>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
ScriptValue copy_value(const ScriptValue& value) {
    // Construct the active alternative directly: libstdc++ 13's variant copy
    // cleanup is invalid when allocation of this String alternative throws.
    if (const auto* number = std::get_if<std::int32_t>(&value))
        return ScriptValue(std::in_place_type<std::int32_t>, *number);
    return ScriptValue(std::in_place_type<std::string>, std::get<std::string>(value));
}
std::size_t value_bytes(const ScriptValue& value) noexcept {
    const auto* text = std::get_if<std::string>(&value);
    return text ? text->size() : sizeof(std::int32_t);
}
bool integer_text_matches(std::int32_t number, std::string_view text) noexcept {
    char decimal[12];
    const auto rendered = std::to_chars(decimal, decimal + sizeof(decimal), number);
    return rendered.ec == std::errc{} && text == std::string_view(decimal, rendered.ptr - decimal);
}
bool same_main_value(const ScriptValue& old, const ScriptValue& next) {
    if (const auto* text = std::get_if<std::string>(&next)) {
        if (const auto* previous = std::get_if<std::string>(&old)) return *previous == *text;
        return integer_text_matches(std::get<std::int32_t>(old), *text);
    }
    const auto number = std::get<std::int32_t>(next);
    if (const auto* previous = std::get_if<std::int32_t>(&old)) return *previous == number;
    const auto& text = std::get<std::string>(old);
    return detail::variant_string_is_numerical(text) && detail::variant_string_integer(text) == number;
}
}
VariableStore::Bank VariableStore::copy_bank(const Bank& source) {
    Bank result;
    for (const auto& entry : source) {
        if (const auto* number = std::get_if<std::int32_t>(&entry.second))
            result.try_emplace(entry.first, std::in_place_type<std::int32_t>, *number);
        else
            result.try_emplace(entry.first, std::in_place_type<std::string>,
                               std::get<std::string>(entry.second));
    }
    return result;
}
VariableStore::VariableStore(const VariableStore& source) : main_(copy_bank(source.main_)) {
    scopes_.reserve(source.scopes_.size());
    for (const auto& bank : source.scopes_) scopes_.push_back(copy_bank(bank));
    entries_ = source.entries_;
    bytes_ = source.bytes_;
    global_dirty_ = source.global_dirty_;
}
VariableStore& VariableStore::operator=(const VariableStore& source) {
    if (this != &source) {
        VariableStore staged(source);
        *this = std::move(staged);
    }
    return *this;
}
void VariableStore::set(std::string_view name, ScriptValue value, VariableTarget target) {
    validate_variable_name(name);
    const auto rejected_write = [&] {
        return " [op=variable-set name=" + std::string(name) + " target="
            + (target == VariableTarget::main ? "main" : target == VariableTarget::current ? "current" : "invalid") + ']';
    };
    try { validate_script_value(value); }
    catch (const std::invalid_argument& error) {
        throw std::invalid_argument(std::string(error.what()) + rejected_write());
    } catch (const std::length_error& error) {
        throw std::length_error(std::string(error.what()) + rejected_write());
    }
    assign_value(name, std::move(value), target);
}
void VariableStore::set_bytes(std::string_view name, std::string bytes, VariableTarget target) {
    validate_variable_name(name);
    if (bytes.size() > maximum_bytes)
        throw std::length_error("variable byte value exceeds the aggregate store budget");
    assign_value(name, ScriptValue(std::in_place_type<std::string>, std::move(bytes)), target);
}
void VariableStore::assign_value(std::string_view name, ScriptValue value, VariableTarget target) {
    if (target != VariableTarget::main && target != VariableTarget::current)
        throw std::invalid_argument("unsupported variable target");
    const bool local = target == VariableTarget::current && !scopes_.empty();
    auto& bank = local ? scopes_.back() : main_;
    const auto old = bank.find(name);
    const bool inserting = old == bank.end();
    // Native main setters compare the old representation before an actual
    // write. Local setters always replace, including a same-value type change.
    if (!local && !inserting && same_main_value(old->second, value)) return;
    const auto released = inserting ? 0 : name.size() + value_bytes(old->second);
    const auto required = name.size() + value_bytes(value);
    if ((inserting && entries_ == maximum_entries) || required > maximum_bytes - (bytes_ - released))
        throw std::length_error("variable store project budget exceeded");
    bank.insert_or_assign(std::string(name), std::move(value));
    entries_ += inserting ? 1 : 0;
    bytes_ = bytes_ - released + required;
    // Native main setters only mark an actual g. write after their equality
    // gate. Publishing after allocation gives our bounded store strong failure
    // behavior; it does not reproduce native allocation-failure dirty effects.
    if (!local && name.compare(0, 2, "g.") == 0) global_dirty_ = true;
}
std::size_t VariableStore::erase(std::string_view name, VariableTarget target) {
    if (!name.empty()) validate_variable_name(name);
    if (target != VariableTarget::main && target != VariableTarget::current)
        throw std::invalid_argument("unsupported variable target");
    const bool local = target == VariableTarget::current && !scopes_.empty();
    auto& bank = local ? scopes_.back() : main_;
    const auto remove = [&](Bank::iterator position) {
        bytes_ -= position->first.size() + value_bytes(position->second);
        --entries_;
        return bank.erase(position);
    };
    if (name.empty()) {
        std::size_t removed = 0;
        for (auto position = bank.begin(); position != bank.end();) {
            if (!local && position->first.compare(0, 2, "s.") == 0) ++position;
            else { position = remove(position); ++removed; }
        }
        return removed;
    }
    const auto exact = bank.find(name);
    if (exact != bank.end()) { remove(exact); return 1; }
    // Allocate the owned prefix before the first mutation. Container erasure
    // then releases entries and budgets without further allocation.
    const std::string prefix = std::string(name) + '.';
    std::size_t removed = 0;
    for (auto position = bank.lower_bound(prefix); position != bank.end()
         && position->first.compare(0, prefix.size(), prefix) == 0;) {
        position = remove(position);
        ++removed;
    }
    return removed;
}
const ScriptValue* VariableStore::find(std::string_view name) const {
    // Only the current local frame participates; older local frames are hidden.
    if (!scopes_.empty()) {
        const auto local = scopes_.back().find(name);
        if (local != scopes_.back().end()) return &local->second;
    }
    const auto main = main_.find(name);
    return main == main_.end() ? nullptr : &main->second;
}
std::optional<ScriptValue> VariableStore::peek(std::string_view name) const {
    validate_variable_name(name);
    if (const auto* value = find(name)) return copy_value(*value);
    return std::nullopt;
}
ScriptValue VariableStore::resolve(std::string_view name) {
    validate_variable_name(name);
    if (const auto* value = find(name)) return copy_value(*value);
    set(name, std::int32_t{0}, VariableTarget::main);
    return std::int32_t{0};
}
std::optional<ScriptValue> VariableStore::peek_current(std::string_view name) const {
    validate_variable_name(name);
    if (!scopes_.empty()) {
        const auto local = scopes_.back().find(name);
        if (local != scopes_.back().end()) return copy_value(local->second);
    }
    return std::nullopt;
}
VariableState VariableStore::snapshot() const {
    VariableState result;
    result.entries = copy_bank(main_);
    result.locals.reserve(scopes_.size());
    for (const auto& bank : scopes_) {
        VariableState local;
        local.entries = copy_bank(bank);
        result.locals.push_back(std::move(local));
    }
    return result;
}
VariableState VariableStore::export_main(std::string_view prefix) const {
    VariableState result;
    for (auto position = main_.lower_bound(prefix); position != main_.end(); ++position) {
        if (position->first.compare(0, prefix.size(), prefix) != 0) break;
        result.entries.emplace(position->first, copy_value(position->second));
    }
    return result;
}
void VariableStore::validate_persistent_text_budget() const {
    // An int32 may take eleven bytes once represented as native bank text.
    constexpr std::size_t max_growth = 11 - sizeof(std::int32_t);
    if (entries_ <= (maximum_bytes - bytes_) / max_growth) return;
    std::size_t remaining = maximum_bytes;
    for (const auto& [name, value] : main_) {
        if (name.compare(0, 2, "g.") != 0 && name.compare(0, 2, "s.") != 0) continue;
        const auto* text = std::get_if<std::string>(&value);
        char decimal[12];
        const auto size = text ? text->size() : static_cast<std::size_t>(
            std::to_chars(decimal, decimal + sizeof(decimal), std::get<std::int32_t>(value)).ptr - decimal);
        if (name.size() + size > remaining)
            throw std::length_error("persistent text representations exceed the restored bank budget");
        remaining -= name.size() + size;
    }
}
void VariableStore::merge_main_text(const VariableState& incoming) {
    if (!incoming.characters.empty() || !incoming.locals.empty())
        throw std::invalid_argument("main text import cannot contain character or local banks");
    VariableStore staged(*this);
    for (const auto& entry : incoming.entries) {
        validate_variable_name(entry.first);
        auto text = script_value_text(entry.second);
        const auto old = staged.main_.find(entry.first);
        const bool inserting = old == staged.main_.end();
        const auto released = inserting ? 0 : entry.first.size() + value_bytes(old->second);
        const auto required = entry.first.size() + text.size();
        if ((inserting && staged.entries_ == maximum_entries)
            || required > maximum_bytes - (staged.bytes_ - released))
            throw std::length_error("main text import exceeds the aggregate variable budget");
        staged.main_.insert_or_assign(entry.first, ScriptValue(std::in_place_type<std::string>, std::move(text)));
        staged.entries_ += inserting ? 1 : 0;
        staged.bytes_ = staged.bytes_ - released + required;
    }
    *this = std::move(staged);
}
void VariableStore::restore(const VariableState& incoming) {
    if (!incoming.characters.empty()) throw std::invalid_argument("native variable character state is unsupported");
    for (const auto& local : incoming.locals)
        if (!local.characters.empty() || !local.locals.empty())
            throw std::invalid_argument("native variable character state or nested local banks are unsupported");
    const auto restored = restore_variable_state(snapshot(), incoming);
    VariableStore staged;
    for (const auto& entry : restored.entries) {
        const auto* bytes = std::get_if<std::string>(&entry.second);
        // An absent incoming g./s. entry retains a value already owned by this
        // store. Rebuilding it is not a new text ingress; preserve raw bytes.
        if (bytes && variable_state_preserves(entry.first) && !incoming.entries.count(entry.first))
            staged.set_bytes(entry.first, *bytes);
        else
            staged.set(entry.first, entry.second);
    }
    for (const auto& local : restored.locals) {
        staged.push_scope();
        for (const auto& entry : local.entries) staged.set(entry.first, entry.second, VariableTarget::current);
    }
    // Story restore retains the existing g./s. main entries. Rebuilding that
    // retained state is not a new native global setter or a successful commit.
    staged.global_dirty_ = global_dirty_;
    *this = std::move(staged);
}
void VariableStore::push_scope() {
    if (scopes_.size() == maximum_scopes) throw std::length_error("variable scope depth exceeds 32");
    scopes_.emplace_back();
}
void VariableStore::pop_scope() {
    if (scopes_.empty()) throw std::logic_error("no variable scope to pop");
    for (const auto& entry : scopes_.back()) bytes_ -= entry.first.size() + value_bytes(entry.second);
    entries_ -= scopes_.back().size();
    scopes_.pop_back();
}
}
