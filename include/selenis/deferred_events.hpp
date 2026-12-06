// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "events.hpp"
#include "commands.hpp"
#include <memory>
#include <vector>

namespace selenis {
// Pending retains insertion order. Suspended retains the untried suffix's
// already frozen dispatch order, and must be consumed before pending.
struct DeferredLayerEventState {
    std::vector<ScriptTag> pending;
    std::vector<ScriptTag> suspended;
};
std::size_t deferred_layer_event_payload_bytes(const ScriptTag& block);

class DeferredLayerEvents;
// An invisible, owned candidate for the next replay batch. Destruction cancels
// it; copying its authority or publishing to a different queue is prohibited.
class DeferredLayerAppend {
public:
    DeferredLayerAppend() noexcept;
    ~DeferredLayerAppend();
    DeferredLayerAppend(DeferredLayerAppend&&) noexcept;
    DeferredLayerAppend& operator=(DeferredLayerAppend&&) noexcept;
    DeferredLayerAppend(const DeferredLayerAppend&) = delete;
    DeferredLayerAppend& operator=(const DeferredLayerAppend&) = delete;
    bool valid() const noexcept;
private:
    friend class DeferredLayerEvents;
    struct Data;
    explicit DeferredLayerAppend(std::unique_ptr<Data>) noexcept;
    std::unique_ptr<Data> data_;
};
// Complete listener blocks, shared by layer and sound-finish consumers and
// separate from host ingress, deferred functions and the handler command FIFO.
// Replay retains an owned frozen batch until finish; callback appends belong
// to the next batch. An explicit supported status restore chooses LIFO; neither
// a general status assignment nor a frame pump is a restore producer.
// Bounds/reentry/error recovery are project policy, not native exception parity.
class DeferredLayerEvents {
public:
    static constexpr std::size_t maximum_pending = EventQueue::maximum_pending;
    static constexpr std::size_t maximum_bytes = EventQueue::maximum_bytes;
    DeferredLayerEvents() = default;
    DeferredLayerEvents(const DeferredLayerEvents&);
    DeferredLayerEvents& operator=(const DeferredLayerEvents&);
    DeferredLayerEvents(DeferredLayerEvents&&) noexcept;
    DeferredLayerEvents& operator=(DeferredLayerEvents&&) noexcept;
    // Value assignment may replace active storage; callers must not retain
    // replay iterators across whole-queue copy/move. Runtime append never does.
    // Copy failure/self-assignment preserve authority; successful assignment
    // invalidates it. A moved-from queue is empty and may be reused.
    void push(const EventRecord& event);
    void push_block(const ScriptTag& block);
    // Deep-copy complete blocks without command-expression/source-line scans.
    // Shared count/byte bounds include active_ as well as the candidate pending_.
    // Existing operations remain allowed, but every successful queue mutation
    // invalidates prepared appends. Failed operations and cancellation do not.
    DeferredLayerAppend stage_append_blocks(
        const std::vector<std::shared_ptr<const ScriptTag>>& blocks);
    bool can_commit_append(const DeferredLayerAppend& append) const noexcept;
    // A successful commit changes only pending_; active replay references stay
    // valid. A foreign, moved-from, used or stale candidate returns false.
    bool commit_append(DeferredLayerAppend&& append) noexcept;
    // Compatibility entry: retain insertion order for existing FIFO callers.
    const std::vector<ScriptTag>& begin_replay();
    // Freeze in dispatch order, newest first. Traverse the returned batch
    // forward, ignore each DispatchEvent bool and finish after the whole batch.
    // A recursive begin or clear is rejected; appends remain in pending_.
    const std::vector<ScriptTag>& begin_replay_lifo();
    // Consume a completed whole batch, preserving callback-appended pending_.
    // Runtime dispatch errors use suspend_replay to retain the untried suffix.
    void finish_replay() noexcept;
    // Consume only the attempted prefix after a dispatch error. The untried
    // suffix retains its frozen order until the next explicit restore/replay;
    // callback appends remain a separate later batch. No allocation is needed.
    bool suspend_replay(std::size_t attempted) noexcept;
    // A running callback/iterator is not a restorable value. Only a quiescent
    // queue, including a suspended untried suffix, can be captured/replaced.
    DeferredLayerEventState capture_state() const;
    void restore_state(const DeferredLayerEventState& state);
    void clear();
    bool replaying() const noexcept { return replaying_; }
    std::size_t size() const noexcept { return pending_.size() + active_.size(); }
    std::size_t byte_count() const noexcept { return pending_bytes_ + active_bytes_; }
    std::size_t retained_bytes() const noexcept;
private:
    void swap_payload(DeferredLayerEvents&) noexcept;
    // Prepared authority belongs to this owner; value copies/moves never take it.
    std::shared_ptr<const unsigned char> append_epoch_;
    std::vector<ScriptTag> pending_, active_;
    std::size_t pending_bytes_ = 0, active_bytes_ = 0;
    bool replaying_ = false;
};
} // namespace selenis
