// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/variable_state.hpp"
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
bool prefix(std::string_view name, char first) noexcept {
    return name.size() >= 2 && name[0] == first && name[1] == '.';
}

VariableStateLimits validate_limits(VariableStateLimits limits) {
    if (!limits.entries || limits.entries > VariableStateLimits::maximum_entries ||
        !limits.banks || limits.banks > VariableStateLimits::maximum_banks ||
        !limits.depth || limits.depth > VariableStateLimits::maximum_depth ||
        !limits.name_bytes || limits.name_bytes > VariableStateLimits::maximum_name_bytes ||
        !limits.value_bytes || limits.value_bytes > VariableStateLimits::maximum_text_bytes ||
        !limits.text_bytes || limits.text_bytes > VariableStateLimits::maximum_text_bytes)
        throw std::invalid_argument("invalid variable-state limits");
    return limits;
}

struct Budget {
    VariableStateLimits limits;
    std::size_t entries = 0, banks = 0, text = 0;

    void bank(std::size_t depth) {
        if (depth > limits.depth || banks == limits.banks)
            throw std::length_error("variable-state bank or depth budget exceeded");
        ++banks;
    }
    void records(std::size_t count) {
        if (count > limits.entries - entries)
            throw std::length_error("variable-state entry budget exceeded");
        entries += count;
    }
    void string(std::string_view value, std::size_t maximum) {
        if (value.size() > maximum || value.size() > limits.text_bytes - text)
            throw std::length_error("variable-state text budget exceeded");
        text += value.size();
    }
};

void charge_value(const ScriptValue& value, Budget& budget) {
    if (const auto* text = std::get_if<std::string>(&value))
        budget.string(*text, budget.limits.value_bytes);
    else
        budget.string(script_value_text(value), budget.limits.value_bytes);
}

void write_bank(FlatMemoryWriter& writer, const VariableState& state,
                Budget& budget, std::size_t depth) {
    budget.bank(depth);
    writer.write_u32(static_cast<std::uint32_t>(state.characters.size()));
    for (const auto character : state.characters) writer.write_u8(character);
    std::size_t count = 0;
    for (const auto& entry : state.entries)
        if (variable_state_exports(entry.first)) ++count;
    budget.records(count);
    writer.write_u32(static_cast<std::uint32_t>(count));
    for (const auto& entry : state.entries) {
        if (!variable_state_exports(entry.first)) continue;
        budget.string(entry.first, budget.limits.name_bytes);
        charge_value(entry.second, budget);
        const auto text = script_value_text(entry.second);
        writer.write_string(entry.first);
        writer.write_string(text);
    }
    if (state.locals.size() > budget.limits.banks - budget.banks)
        throw std::length_error("variable-state local bank budget exceeded");
    writer.write_u32(static_cast<std::uint32_t>(state.locals.size()));
    for (const auto& local : state.locals) write_bank(writer, local, budget, depth + 1);
}

VariableState read_bank(FlatMemoryReader& reader, Budget& budget, std::size_t depth) {
    budget.bank(depth);
    VariableState state;
    const auto characters = reader.read_u32();
    if (characters > 256) throw std::length_error("variable-state character count exceeds 256");
    if (characters > reader.remaining()) throw std::invalid_argument("truncated variable-state characters");
    for (std::uint32_t i = 0; i < characters; ++i) state.characters.insert(reader.read_u8());
    const auto count = reader.read_u32();
    budget.records(count);
    if (count > reader.remaining() / 8)
        throw std::invalid_argument("truncated variable-state records");
    for (std::uint32_t i = 0; i < count; ++i) {
        auto name = reader.read_string();
        budget.string(name, budget.limits.name_bytes);
        auto value = reader.read_string();
        budget.string(value, budget.limits.value_bytes);
        // The checked native map uses emplace_unique: the first duplicate wins.
        state.entries.try_emplace(std::move(name), std::move(value));
    }
    const auto locals = reader.read_u32();
    if (locals > budget.limits.banks - budget.banks)
        throw std::length_error("variable-state local bank budget exceeded");
    if (locals > reader.remaining() / 12)
        throw std::invalid_argument("truncated variable-state local banks");
    state.locals.reserve(locals);
    for (std::uint32_t i = 0; i < locals; ++i) state.locals.push_back(read_bank(reader, budget, depth + 1));
    return state;
}

void validate_bank(const VariableState& state, Budget& budget, std::size_t depth) {
    budget.bank(depth);
    budget.records(state.entries.size());
    for (const auto& entry : state.entries) {
        budget.string(entry.first, budget.limits.name_bytes);
        charge_value(entry.second, budget);
    }
    if (state.locals.size() > budget.limits.banks - budget.banks)
        throw std::length_error("variable-state local bank budget exceeded");
    for (const auto& local : state.locals) validate_bank(local, budget, depth + 1);
}

void materialize_text(VariableState& state) {
    for (auto& entry : state.entries) entry.second = script_value_text(entry.second);
    for (auto& local : state.locals) materialize_text(local);
}
}

bool variable_state_exports(std::string_view name) noexcept {
    return !variable_state_preserves(name) && !prefix(name, 't');
}

bool variable_state_preserves(std::string_view name) noexcept {
    return prefix(name, 'g') || prefix(name, 's');
}

void write_variable_state(FlatMemoryWriter& writer, const VariableState& state,
                          VariableStateLimits limits) {
    Budget budget{validate_limits(limits)};
    auto staged = writer;
    write_bank(staged, state, budget, 1);
    writer = std::move(staged);
}

VariableState read_variable_state(FlatMemoryReader& reader, VariableStateLimits limits) {
    Budget budget{validate_limits(limits)};
    auto staged = reader;
    auto result = read_bank(staged, budget, 1);
    reader = std::move(staged);
    return result;
}

VariableState restore_variable_state(const VariableState& current, const VariableState& incoming,
                                     VariableStateLimits limits) {
    limits = validate_limits(limits);
    Budget input_budget{limits};
    validate_bank(incoming, input_budget, 1);
    auto result = incoming;
    materialize_text(result);
    for (const auto& entry : current.entries) {
        if (!variable_state_preserves(entry.first) || result.entries.count(entry.first)) continue;
        // Validate retained values before allocating their owned copy.
        input_budget.string(entry.first, limits.name_bytes);
        charge_value(entry.second, input_budget);
        input_budget.records(1);
        result.entries.emplace(entry.first, entry.second);
    }
    return result;
}
}
