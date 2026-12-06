// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "capacity_defaults.hpp"
#include "values.hpp"
#include "variable_state.hpp"
#include <cstddef>
#include <map>
#include <optional>
#include <vector>

namespace selenis {
enum class VariableTarget { main, current };
class VariableStore {
public:
    VariableStore() = default;
    VariableStore(const VariableStore& source);
    VariableStore& operator=(const VariableStore& source);
    VariableStore(VariableStore&&) noexcept = default;
    VariableStore& operator=(VariableStore&&) noexcept = default;
    // Explicit project limits, not recovered native container maxima.
    static constexpr std::size_t maximum_entries = capacity::entries;
    static constexpr std::size_t maximum_bytes = capacity::variable_bytes;
    static constexpr std::size_t maximum_scopes = 32;
    void set(std::string_view name, ScriptValue value, VariableTarget target = VariableTarget::main);
    // Explicit owned byte producer/import. Values retain every byte, including
    // NUL and invalid UTF-8; ordinary set keeps its strict text contract.
    // Names, targets and aggregate store limits are unchanged. Failure preserves
    // the old bank and accounting. Runtime's var data path uses this byte domain.
    void set_bytes(std::string_view name, std::string bytes, VariableTarget target = VariableTarget::main);
    // Exact match first; absent names remove dotted children. Empty main clears
    // non-system entries, while an empty current local clears that entire bank.
    std::size_t erase(std::string_view name, VariableTarget target = VariableTarget::main);
    // Missing reads create integer zero in the main bank, as observed statically.
    ScriptValue resolve(std::string_view name);
    std::optional<ScriptValue> peek(std::string_view name) const;
    // A native local-only existence query must not fall back to the main bank.
    std::optional<ScriptValue> peek_current(std::string_view name) const;
    // Exact typed observation, including explicit byte values. Copies/assignment
    // preserve it; native restore below is deliberately a different contract.
    VariableState snapshot() const;
    // Main bank only, with a byte-prefix filter. Locals and character state do
    // not belong to the native SerializePart/DeserializePart consumer.
    VariableState export_main(std::string_view prefix = {}) const;
    void validate_persistent_text_budget() const;
    // Merge text representations directly, including a same-text type change.
    // Unlike ordinary main SetString, this import does not use same-value
    // suppression or mark global writes dirty. Failure preserves all banks.
    void merge_main_text(const VariableState& incoming);
    bool global_dirty() const noexcept { return global_dirty_; }
    void clear_global_dirty() noexcept { global_dirty_ = false; }
    void inherit_global_dirty(const VariableStore& live) noexcept { global_dirty_=live.global_dirty_; }
    // Incoming native text-bank values normalize Integer to String and retain
    // ordinary text validation. Absent incoming g./s. entries keep the existing
    // typed owned value, including raw bytes; they are not a fresh text ingress.
    // Binary incoming snapshots require the explicit byte/portable import.
    // Unsupported native character state remains explicit.
    void restore(const VariableState& incoming);
    void push_scope();
    void pop_scope();
    std::size_t scope_depth() const noexcept { return scopes_.size(); }
    std::size_t size() const noexcept { return entries_; }
    std::size_t byte_count() const noexcept { return bytes_; }
private:
    using Bank = std::map<std::string, ScriptValue, std::less<>>;
    // Both ingress paths validate the name/value before this shared publication.
    void assign_value(std::string_view name, ScriptValue value, VariableTarget target);
    static Bank copy_bank(const Bank& source);
    const ScriptValue* find(std::string_view name) const;
    Bank main_;
    std::vector<Bank> scopes_;
    std::size_t entries_ = 0, bytes_ = 0;
    bool global_dirty_ = false;
};
}
