// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/command_policy.hpp"
#include "selenis/executable_parameters.hpp"
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace selenis {
namespace {
bool letter(char value) noexcept {
    return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') || value == '_';
}
void validate_parameter_name(std::string_view name) {
    if (name.empty() || name.size() > ExecutableParameters::maximum_name_bytes || !letter(name.front()))
        throw std::invalid_argument("executable parameter name requires 1..64 ASCII identifier bytes");
    for (const char value : name)
        if (!letter(value) && !(value >= '0' && value <= '9'))
            throw std::invalid_argument("executable parameter name requires an ASCII identifier");
}
void validate_local_selector(const std::string& value) {
    validate_script_value(ScriptValue(value));
    for (const unsigned char byte : value)
        if (byte > 0x7e)
            throw std::invalid_argument("executable parameter writelocal requires printable ASCII");
}
}

ExecutableParameters::ExecutableParameters(Entries entries) : entries_(std::move(entries)) {
    if (entries_.size() > maximum_entries)
        throw std::length_error("executable parameters exceed 128 entries");
    for (const auto& entry : entries_) {
        validate_parameter_name(entry.first);
        validate_script_value(ScriptValue(entry.second));
        if (entry.first.size() > maximum_bytes - bytes_)
            throw std::length_error("executable parameters exceed 64 KiB payload");
        bytes_ += entry.first.size();
        if (entry.second.size() > maximum_bytes - bytes_)
            throw std::length_error("executable parameters exceed 64 KiB payload");
        bytes_ += entry.second.size();
    }
}

ExecutableParameters ExecutableParameters::parse(const std::vector<std::string>& assignments) {
    if (assignments.size() > maximum_entries)
        throw std::length_error("executable parameters exceed 128 entries");
    Entries entries;
    std::size_t bytes = 0;
    for (const auto& assignment : assignments) {
        const auto equals = assignment.find('=');
        if (equals == std::string::npos)
            throw std::invalid_argument("executable parameter argument requires key=value");
        const std::string_view key(assignment.data(), equals);
        validate_parameter_name(key);
        if (assignment.size() - 1 > maximum_bytes - bytes)
            throw std::length_error("executable parameters exceed 64 KiB payload");
        bytes += assignment.size() - 1;
        auto value = assignment.substr(equals + 1);
        validate_script_value(ScriptValue(value));
        if (!entries.emplace(std::string(key), std::move(value)).second)
            throw std::invalid_argument("duplicate executable parameter name");
    }
    return ExecutableParameters(std::move(entries));
}

bool ExecutableParameters::contains(std::string_view name) const {
    validate_parameter_name(name);
    return entries_.find(name) != entries_.end();
}

std::optional<std::string> ExecutableParameters::find(std::string_view name) const {
    validate_parameter_name(name);
    const auto found = entries_.find(name);
    if (found == entries_.end()) return std::nullopt;
    return found->second;
}

std::size_t execute_executable_parameters(
    VariableStore& store, const ScriptTag& tag, const ExecutableParametersQuery& provider) {
    static_assert(std::is_nothrow_move_assignable_v<VariableStore>);
    if (tag.name != "var") throw std::invalid_argument("expected executable parameter var tag");
    for (const auto& entry : tag.parameters)
        if (entry.first != "name" && entry.first != "system" && entry.first != "writelocal")
            { if (!command_log_and_return) throw std::invalid_argument("unsupported executable parameter var field: " + entry.first); }
    const auto system = tag.parameters.find("system");
    if (system == tag.parameters.end() || system->second != "get_exe_parameter")
        throw std::invalid_argument("expected exact get_exe_parameter system selector");
    const auto name = tag.parameters.find("name");
    if (name == tag.parameters.end())
        throw std::invalid_argument("executable parameters require an explicit variable prefix");
    validate_variable_name(name->second);
    auto target = VariableTarget::main;
    const auto local = tag.parameters.find("writelocal");
    if (local != tag.parameters.end()) {
        validate_local_selector(local->second);
        if (local->second != "0") target = VariableTarget::current;
    }
    if (!provider)
        throw std::logic_error("unsupported var system get_exe_parameter: explicit named parameter provider required");
    const auto parameters = provider();
    if (parameters.entries().empty()) return 0;
    auto staged = store;
    for (const auto& entry : parameters.entries()) {
        std::string key = name->second + '.' + entry.first;
        staged.set(key, ScriptValue(entry.second), target);
    }
    store = std::move(staged);
    return parameters.size();
}
}
