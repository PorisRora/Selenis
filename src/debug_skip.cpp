// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/debug_skip.hpp"
#include "selenis/contracts.hpp"
#include "script_text.hpp"
#include <limits>
#include <stdexcept>

namespace selenis {
namespace {
std::int32_t field_number(const std::optional<double>& field) {
    return field ? normalize_key_number(*field) : -1;
}

std::size_t selected_size(const ScriptScheduler& scheduler) {
    if (!scheduler.started())
        throw std::logic_error("debug skip target requires a started registered program");
    const auto size = scheduler.program_size(scheduler.selected_id());
    if (!size) throw std::logic_error("debug skip selected program is not registered");
    return *size;
}

DebugSkipTarget checked_target(std::size_t index, std::size_t size,
                              DebugSkipSelection selected_by) {
    if (index > size || index > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()))
        throw std::out_of_range("debug skip target exceeds the registered program");
    return {static_cast<std::int32_t>(index), selected_by};
}

void validate_label(std::string_view label, IdentifierPolicy policy) {
    if (label.size() > ScriptScheduler::maximum_label_bytes)
        throw std::length_error("debug skip label exceeds 128 bytes");
    if (!label.empty() && !detail::valid_script_name(label, policy))
        throw std::invalid_argument("debug skip label violates the selected identifier policy");
}
}

std::optional<DebugSkipTarget> resolve_debug_skip(
    const ScriptScheduler& scheduler, const DebugSkipRequest& request,
    const DebugSkipLabelQuery& label_query, IdentifierPolicy policy) {
    detail::checked_identifier_policy(policy);
    const auto index = field_number(request.index);
    const auto line = field_number(request.line);
    if (request.label) validate_label(*request.label, policy);
    // The explicit target is an engine-global signed block index. Only a
    // wait boundary compares it; the currently selected file is not a bound.
    if (index != -1) return DebugSkipTarget{index, DebugSkipSelection::index};
    if (line == -1 && (!request.label || request.label->empty())) return std::nullopt;
    const auto size = selected_size(scheduler);
    if (line != -1) {
        for (std::size_t candidate = 0; candidate < size; ++candidate) {
            const auto block = scheduler.program_block(scheduler.selected_id(), candidate);
            if (block && block->line == line)
                return checked_target(candidate, size, DebugSkipSelection::line);
        }
    }
    if (!request.label || request.label->empty()) return std::nullopt;
    if (!label_query)
        throw std::logic_error("debug skip label resolution requires a real program label query");
    const auto found = label_query(scheduler.selected_id(), *request.label);
    if (!found) return std::nullopt;
    return checked_target(*found, size, DebugSkipSelection::label);
}

DebugSkipAction debug_skip_action(std::int32_t target,
                                 const ScriptScheduler& scheduler) {
    if (target == 0 || !scheduler.started()) return DebugSkipAction::none;
    const auto status = scheduler.status();
    if (status != 1 && status != 3 && status != 4) return DebugSkipAction::none;
    // The scheduler cursor already advanced before the wait command ran.
    if (status == 3 || target < 0 || scheduler.position().index >= static_cast<std::size_t>(target))
        return DebugSkipAction::complete;
    if (status == 4) return DebugSkipAction::release_time_wait;
    return DebugSkipAction::none;
}
}
