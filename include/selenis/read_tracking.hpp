// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "capacity_defaults.hpp"
#include "commands.hpp"
#include "identifier_policy.hpp"
#include "skip_commands.hpp"
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>

namespace selenis {
struct AlreadyreadCommandRequest {
    bool mode = true;
    bool clear = false;
};

struct ReadTrackingLimits {
    static constexpr std::size_t maximum_files = 1024;
    static constexpr std::size_t maximum_entries = 524288;
    static constexpr std::size_t maximum_bytes = 3 * 1024 * 1024;
    std::size_t files = maximum_files;
    std::size_t entries = maximum_entries;
    std::size_t bytes = maximum_bytes;
};

struct ReadTrackingEffects {
    bool tracked = false;
    bool previously_read = false;
    bool inserted = false;
    bool command_skip_stopped = false;
    // Integer 0/1 write to s.status.alreadyread, only on a cached-state change.
    std::optional<bool> already_read_status;
};

struct ReadTrackingSnapshot {
    using History = std::map<std::string, std::set<std::int32_t>, std::less<>>;
    History history;
    bool enabled = true;
    bool last_already_read = false;
};

// Original session-owned file/block history, not a native save/serialization API.
// The embedding owner serializes access alongside its scheduler and skip state.
class ReadTracking {
public:
    using History = ReadTrackingSnapshot::History;
    // Bounded UTF-8 history key and the scheduler's zero-based block range.
    static constexpr std::size_t maximum_file_bytes = 256;
    static constexpr auto maximum_block_count = static_cast<std::int32_t>(capacity::blocks);
    explicit ReadTracking(ReadTrackingLimits limits = {},
                          IdentifierPolicy policy = IdentifierPolicy::strict_utf8);
    bool enabled() const noexcept { return enabled_; }
    bool last_already_read() const noexcept { return last_already_read_; }
    std::size_t file_count() const noexcept { return read_.size(); }
    std::size_t entry_count() const noexcept { return extent_.entries; }
    std::size_t byte_count() const noexcept { return extent_.bytes; }
    bool is_read(std::string_view file, std::int32_t index) const;
    const History& history() const noexcept { return read_; }
    const ReadTrackingLimits& limits() const noexcept { return limits_; }
    IdentifierPolicy identifier_policy() const noexcept { return identifier_policy_; }
    ReadTrackingSnapshot snapshot() const;
    // Complete slot state, including the cached read-status flag. Validation
    // and owning copies precede publication; restore_history stays marks-only.
    void restore_snapshot(const ReadTrackingSnapshot& snapshot);
    bool can_swap(const ReadTracking& other) const noexcept;
    // Requires can_swap; publication exchanges state, not policy or limits.
    void swap(ReadTracking& other) noexcept;
    friend void swap(ReadTracking& left, ReadTracking& right) noexcept { left.swap(right); }
    // Import only the persistent file/block marks. Live enabled/cached query
    // flags remain owned by the current Runtime and are not a saved slot.
    void restore_history(History history);

    // Mode does not clear history; clear does not reset the cached read status.
    void apply(const AlreadyreadCommandRequest& request) noexcept;
    // Actual registered program blocks only, immediately before generic dispatch.
    // Supply the consumed block's canonical ID/index, not source line or Lua origin.
    // Disabled mode and exact alreadyread blocks are excluded without validation/IO.
    // Validation/budget/allocation failure preserves both history and skip state.
    ReadTrackingEffects observe_program_block(std::string_view file, std::int32_t index,
                                              std::string_view command_name,
                                              SkipCommandState& skip);
private:
    struct HistoryExtent {
        HistoryExtent() = default;
        HistoryExtent(const HistoryExtent&) = default;
        HistoryExtent& operator=(const HistoryExtent&) = default;
        HistoryExtent(HistoryExtent&& other) noexcept { *this = std::move(other); }
        HistoryExtent& operator=(HistoryExtent&& other) noexcept {
            if (this != &other) {
                entries = std::exchange(other.entries, 0);
                bytes = std::exchange(other.bytes, 0);
            }
            return *this;
        }
        std::size_t entries = 0, bytes = 0;
    };
    HistoryExtent validate_history(const History& history) const;
    IdentifierPolicy identifier_policy_;
    ReadTrackingLimits limits_;
    History read_;
    HistoryExtent extent_;
    bool enabled_ = true;
    bool last_already_read_ = false;
};

// Final converted/expanded fields from bounded ingress. No dollar-prefix rescan.
// Only the full String "0" disables mode; only the full String "1" clears.
AlreadyreadCommandRequest parse_alreadyread_command(const ScriptTag& tag);
void execute_alreadyread_command(ReadTracking& tracking, const ScriptTag& tag);
}
