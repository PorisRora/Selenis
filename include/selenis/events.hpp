// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "encoding.hpp"
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {
// Owned event payload; source lines and command-expression expansion do not apply.
struct EventRecord {
    std::string name;
    std::map<std::string, std::string> parameters;
    EngineCharset string_charset = EngineCharset::utf8;
};

// FIFO storage only. The event currently being dispatched has already been
// removed and is never reconstructed from an archive.
struct EventQueueState {
    std::vector<EventRecord> pending;
};

enum class EventFilterAction { dispatch, return_false, return_true };
// Takes an already-converted int32 result, not a Lua value or an error status.
EventFilterAction event_filter_action(std::int32_t result) noexcept;

// Project bounds, not recovered native limits. Empty names and binary strings survive.
std::size_t validate_event(const EventRecord& event);
std::size_t validate_event(std::string_view name,
    const std::map<std::string,std::string>& parameters);
// Declared owning storage: string capacities and bounded container allowances,
// not a measurement of implementation-specific allocator bookkeeping.
std::size_t event_payload_storage_bytes(const std::string& name,
    const std::map<std::string,std::string>& parameters) noexcept;

// Explicit storage only: no callbacks, frame loop, native status or Lua ownership.
class EventQueue {
public:
    static constexpr std::size_t maximum_pending = 1024;
    static constexpr std::size_t maximum_bytes = 4 * 1024 * 1024;
    EventQueue() = default;
    EventQueue(const EventQueue&) = delete;
    EventQueue& operator=(const EventQueue&) = delete;
    EventQueue(EventQueue&&) = delete;
    EventQueue& operator=(EventQueue&&) = delete;
    void push(const EventRecord& event);
    EventRecord pop_front();
    EventRecord pop_back();
    EventQueueState capture_state() const;
    // Validate and prepare all owned values before replacing this queue. No
    // callback runs here; the existing pump remains the only FIFO consumer.
    void restore_state(const EventQueueState& state);
    void swap(EventQueue& other) noexcept;
    void clear() noexcept;
    std::size_t size() const noexcept { return events_.size(); }
    std::size_t byte_count() const noexcept { return bytes_; }
    std::size_t retained_bytes() const noexcept;
private:
    struct Entry {
        EventRecord event;
        std::size_t bytes;
    };
    std::deque<Entry> events_;
    std::size_t bytes_ = 0;
};
}
