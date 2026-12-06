// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/events.hpp"
#include <stdexcept>
#include <limits>
#include <type_traits>
#include <utility>

namespace selenis {
void EventQueue::swap(EventQueue& other) noexcept {
    events_.swap(other.events_);
    std::swap(bytes_, other.bytes_);
}
EventFilterAction event_filter_action(std::int32_t result) noexcept {
    if (result == 0) return EventFilterAction::dispatch;
    return result == 2 ? EventFilterAction::return_true : EventFilterAction::return_false;
}

std::size_t validate_event(const EventRecord& event) {
    engine_charset(static_cast<std::int32_t>(event.string_charset));
    return validate_event(event.name,event.parameters);
}
std::size_t validate_event(std::string_view name,
        const std::map<std::string,std::string>& parameters) {
    if (name.size() > 128)
        throw std::length_error("event name exceeds project 128-byte bound");
    if (parameters.size() > 128)
        throw std::length_error("event parameter count exceeds project 128-field bound");
    std::size_t bytes = name.size();
    for (const auto& field : parameters) {
        if (field.first.size() > 128 || field.second.size() > 16 * 1024)
            throw std::length_error("event key/value exceeds project bounds");
        bytes += field.first.size() + field.second.size();
    }
    if (bytes > 64 * 1024)
        throw std::length_error("event payload exceeds project 64-KiB bound");
    return bytes;
}
namespace {
std::size_t retained_add(std::size_t a,std::size_t b) noexcept {
    const auto maximum=std::numeric_limits<std::size_t>::max();
    return b>maximum-a ? maximum : a+b;
}
}
std::size_t event_payload_storage_bytes(const std::string& name,
        const std::map<std::string,std::string>& parameters) noexcept {
    std::size_t bytes=name.capacity();
    for (const auto& field : parameters) {
        // The pair owns both string headers; four pointers reserve node links
        // and alignment under the project's portable storage-credit policy.
        bytes=retained_add(bytes,sizeof(field)+4*sizeof(void*));
        bytes=retained_add(bytes,field.first.capacity());
        bytes=retained_add(bytes,field.second.capacity());
    }
    return bytes;
}
std::size_t EventQueue::retained_bytes() const noexcept {
    // Reserve spare blocks and a maximum-sized deque index even after popping
    // a previously full queue. The live entries have an additional block/slack
    // allowance; this deliberately counts declared storage rather than wire.
    std::size_t bytes=2048+2*maximum_pending*sizeof(void*)
        +events_.size()*2*(sizeof(Entry)+sizeof(void*));
    for (const auto& entry : events_)
        bytes=retained_add(bytes,event_payload_storage_bytes(entry.event.name,entry.event.parameters));
    return bytes;
}

void EventQueue::push(const EventRecord& event) {
    const auto bytes = validate_event(event);
    if (events_.size() >= maximum_pending || bytes > maximum_bytes - bytes_)
        throw std::length_error("event queue exceeds project count/byte budget");
    events_.push_back(Entry{event, bytes});
    bytes_ += bytes;
}

static_assert(std::is_nothrow_move_constructible<EventRecord>::value,
              "event extraction must not fail after moving the stored payload");

EventRecord EventQueue::pop_front() {
    if (events_.empty()) throw std::logic_error("cannot pop empty event queue");
    auto result = std::move(events_.front().event);
    bytes_ -= events_.front().bytes;
    events_.pop_front();
    return result;
}

EventRecord EventQueue::pop_back() {
    if (events_.empty()) throw std::logic_error("cannot pop empty event queue");
    auto result = std::move(events_.back().event);
    bytes_ -= events_.back().bytes;
    events_.pop_back();
    return result;
}

EventQueueState EventQueue::capture_state() const {
    EventQueueState state;
    state.pending.reserve(events_.size());
    for (const auto& entry : events_) state.pending.push_back(entry.event);
    return state;
}

void EventQueue::restore_state(const EventQueueState& state) {
    if (state.pending.size() > maximum_pending)
        throw std::length_error("event queue exceeds project count/byte budget");
    std::deque<Entry> prepared;
    std::size_t bytes = 0;
    for (const auto& event : state.pending) {
        const auto item_bytes = validate_event(event);
        if (item_bytes > maximum_bytes - bytes)
            throw std::length_error("event queue exceeds project count/byte budget");
        prepared.push_back(Entry{event, item_bytes});
        bytes += item_bytes;
    }
    events_.swap(prepared);
    bytes_ = bytes;
}

void EventQueue::clear() noexcept { events_.clear(); bytes_ = 0; }
}
