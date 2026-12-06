// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/read_tracking.hpp"
#include "script_text.hpp"
#include <exception>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
void validate_position(std::string_view file, std::int32_t index) {
    if (!detail::valid_script_text(file, ReadTracking::maximum_file_bytes, IdentifierPolicy::strict_utf8))
        throw std::invalid_argument("read tracking program ID requires bounded UTF-8 without ASCII controls");
    if (index < 0 || index >= ReadTracking::maximum_block_count)
        throw std::invalid_argument("read tracking block index exceeds project program bounds");
}

void validate_name(std::string_view name, IdentifierPolicy policy) {
    if (name.empty() || name.size() > 128)
        throw std::invalid_argument("read tracking requires a bounded command name");
    if (!conditional_command(name) && !detail::valid_script_name(name, policy))
        throw std::invalid_argument("read tracking command name violates the selected identifier policy");
}
}

ReadTracking::ReadTracking(ReadTrackingLimits limits, IdentifierPolicy policy)
    : identifier_policy_(detail::checked_identifier_policy(policy)), limits_(limits) {
    if (!limits.files || limits.files > ReadTrackingLimits::maximum_files
        || !limits.entries || limits.entries > ReadTrackingLimits::maximum_entries
        || !limits.bytes || limits.bytes > ReadTrackingLimits::maximum_bytes)
        throw std::invalid_argument("invalid read tracking limits");
}

bool ReadTracking::is_read(std::string_view file, std::int32_t index) const {
    validate_position(file, index);
    const auto found = read_.find(file);
    return found != read_.end() && found->second.count(index) != 0;
}
ReadTracking::HistoryExtent ReadTracking::validate_history(const History& history) const {
    if (history.size() > limits_.files)
        throw std::length_error("read history exceeds the file budget");
    HistoryExtent extent;
    for (const auto& file : history) {
        validate_position(file.first, 0);
        if (file.second.size() > limits_.entries - extent.entries)
            throw std::length_error("read history exceeds the entry budget");
        extent.entries += file.second.size();
        const auto required = file.first.size() + file.second.size() * sizeof(std::int32_t);
        if (required > limits_.bytes - extent.bytes)
            throw std::length_error("read history exceeds the byte budget");
        extent.bytes += required;
        for (const auto index : file.second) validate_position(file.first, index);
    }
    return extent;
}
void ReadTracking::restore_history(History history) {
    const auto extent = validate_history(history);
    read_.swap(history);
    extent_ = extent;
}
ReadTrackingSnapshot ReadTracking::snapshot() const {
    return {read_, enabled_, last_already_read_};
}
void ReadTracking::restore_snapshot(const ReadTrackingSnapshot& snapshot) {
    restore_history(snapshot.history);
    enabled_ = snapshot.enabled;
    last_already_read_ = snapshot.last_already_read;
}
bool ReadTracking::can_swap(const ReadTracking& other) const noexcept {
    return identifier_policy_ == other.identifier_policy_ && limits_.files == other.limits_.files
        && limits_.entries == other.limits_.entries && limits_.bytes == other.limits_.bytes;
}
void ReadTracking::swap(ReadTracking& other) noexcept {
    if (!can_swap(other)) std::terminate();
    read_.swap(other.read_);
    using std::swap;
    swap(extent_, other.extent_);
    swap(enabled_, other.enabled_);
    swap(last_already_read_, other.last_already_read_);
}

void ReadTracking::apply(const AlreadyreadCommandRequest& request) noexcept {
    enabled_ = request.mode;
    if (request.clear) {
        read_.clear();
        extent_ = {};
    }
}

ReadTrackingEffects ReadTracking::observe_program_block(std::string_view file, std::int32_t index,
                                                        std::string_view command_name,
                                                        SkipCommandState& skip) {
    if (!enabled_ || command_name == "alreadyread") return {};
    validate_position(file, index);
    validate_name(command_name, identifier_policy_);
    const auto found = read_.find(file);
    const bool was_read = found != read_.end() && found->second.count(index) != 0;
    if (!was_read) {
        const auto required = sizeof(index) + (found == read_.end() ? file.size() : 0);
        if ((found == read_.end() && read_.size() == limits_.files)
            || entry_count() == limits_.entries || required > limits_.bytes - byte_count())
            throw std::length_error("read tracking exceeds project count/byte budget");
        // Finish all allocations before publishing skip or cached status changes.
        // A new file owns its first mark before its map node becomes visible.
        if (found == read_.end()) {
            std::set<std::int32_t> marks{index};
            read_.emplace(std::string(file), std::move(marks));
        } else {
            found->second.insert(index);
        }
        ++extent_.entries;
        extent_.bytes += required;
    }
    ReadTrackingEffects effects;
    effects.tracked = true;
    effects.previously_read = was_read;
    effects.inserted = !was_read;
    if (!was_read && !skip.unread) {
        effects.command_skip_stopped = skip.command_skip;
        skip.command_skip = false;
    }
    if (last_already_read_ != was_read) effects.already_read_status = was_read;
    last_already_read_ = was_read;
    return effects;
}

AlreadyreadCommandRequest parse_alreadyread_command(const ScriptTag& tag) {
    if (tag.name != "alreadyread") throw std::invalid_argument("expected alreadyread tag");
    AlreadyreadCommandRequest request;
    const auto mode = tag.parameters.find("mode");
    if (mode != tag.parameters.end()) request.mode = mode->second != "0";
    const auto clear = tag.parameters.find("clear");
    if (clear != tag.parameters.end()) request.clear = clear->second == "1";
    return request;
}

void execute_alreadyread_command(ReadTracking& tracking, const ScriptTag& tag) {
    tracking.apply(parse_alreadyread_command(tag));
}
}
