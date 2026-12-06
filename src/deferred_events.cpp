// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/deferred_events.hpp"
#include <algorithm>
#include <stdexcept>
#include <limits>
#include <type_traits>
#include <utility>

namespace selenis {
std::size_t deferred_layer_event_payload_bytes(const ScriptTag& block) {
    if (block.source.size() > 1024)
        throw std::length_error("deferred layer source exceeds project byte bounds");
    const auto bytes = validate_event(block.name,block.parameters) + block.source.size();
    if (bytes > 64 * 1024)
        throw std::length_error("deferred layer source exceeds project byte bounds");
    return bytes;
}
namespace {
std::size_t block_bytes(const ScriptTag& block) { return deferred_layer_event_payload_bytes(block); }
}
std::size_t DeferredLayerEvents::retained_bytes() const noexcept {
    const auto maximum=std::numeric_limits<std::size_t>::max();
    std::size_t bytes=(pending_.capacity()+active_.capacity())*sizeof(ScriptTag)+4*sizeof(void*);
    const auto charge=[&](std::size_t value) { bytes=value>maximum-bytes ? maximum : bytes+value; };
    for (const auto* values : {&pending_,&active_}) for (const auto& block : *values) {
        charge(event_payload_storage_bytes(block.name,block.parameters));
        charge(block.source.capacity());
    }
    return bytes;
}
struct DeferredLayerAppend::Data {
    std::shared_ptr<const unsigned char> epoch;
    std::vector<ScriptTag> pending;
    std::size_t pending_bytes = 0;
};
DeferredLayerAppend::DeferredLayerAppend() noexcept = default;
DeferredLayerAppend::~DeferredLayerAppend() = default;
DeferredLayerAppend::DeferredLayerAppend(DeferredLayerAppend&&) noexcept = default;
DeferredLayerAppend& DeferredLayerAppend::operator=(DeferredLayerAppend&&) noexcept = default;
DeferredLayerAppend::DeferredLayerAppend(std::unique_ptr<Data> data) noexcept
    : data_(std::move(data)) {}
bool DeferredLayerAppend::valid() const noexcept { return static_cast<bool>(data_); }

DeferredLayerEvents::DeferredLayerEvents(const DeferredLayerEvents& other)
    : pending_(other.pending_), active_(other.active_), pending_bytes_(other.pending_bytes_),
      active_bytes_(other.active_bytes_), replaying_(other.replaying_) {}
DeferredLayerEvents& DeferredLayerEvents::operator=(const DeferredLayerEvents& other) {
    if (this == &other) return *this;
    DeferredLayerEvents next(other);
    swap_payload(next);
    append_epoch_.reset();
    return *this;
}
DeferredLayerEvents::DeferredLayerEvents(DeferredLayerEvents&& other) noexcept
    : pending_(std::move(other.pending_)), active_(std::move(other.active_)),
      pending_bytes_(std::exchange(other.pending_bytes_, 0)),
      active_bytes_(std::exchange(other.active_bytes_, 0)),
      replaying_(std::exchange(other.replaying_, false)) {
    other.pending_.clear(); other.active_.clear();
    other.append_epoch_.reset();
}
DeferredLayerEvents& DeferredLayerEvents::operator=(DeferredLayerEvents&& other) noexcept {
    if (this == &other) return *this;
    DeferredLayerEvents next(std::move(other));
    swap_payload(next);
    append_epoch_.reset();
    return *this;
}
void DeferredLayerEvents::swap_payload(DeferredLayerEvents& other) noexcept {
    using std::swap;
    pending_.swap(other.pending_); active_.swap(other.active_);
    swap(pending_bytes_, other.pending_bytes_); swap(active_bytes_, other.active_bytes_);
    swap(replaying_, other.replaying_);
}

void DeferredLayerEvents::push(const EventRecord& event) {
    validate_event(event);
    push_block({event.name, event.parameters, "", 0, false, false, event.string_charset});
}
void DeferredLayerEvents::push_block(const ScriptTag& block) {
    const auto bytes = block_bytes(block);
    if (size() >= maximum_pending || bytes > maximum_bytes - byte_count())
        throw std::length_error("deferred layer event budget exceeded");
    pending_.push_back(block);
    pending_bytes_ += bytes;
    append_epoch_.reset();
}
DeferredLayerAppend DeferredLayerEvents::stage_append_blocks(
    const std::vector<std::shared_ptr<const ScriptTag>>& blocks) {
    if (blocks.size() > maximum_pending - size())
        throw std::length_error("deferred layer event budget exceeded");
    const auto available_bytes = maximum_bytes - byte_count();
    std::size_t added_bytes = 0;
    for (const auto& block : blocks) {
        if (!block) throw std::invalid_argument("deferred layer block is null");
        const auto bytes = block_bytes(*block);
        if (bytes > available_bytes - added_bytes)
            throw std::length_error("deferred layer event budget exceeded");
        added_bytes += bytes;
    }
    auto data = std::make_unique<DeferredLayerAppend::Data>();
    data->pending.reserve(pending_.size() + blocks.size());
    data->pending.insert(data->pending.end(), pending_.begin(), pending_.end());
    for (const auto& block : blocks) data->pending.push_back(*block);
    data->pending_bytes = pending_bytes_ + added_bytes;
    data->epoch = append_epoch_ ? append_epoch_ : std::make_shared<const unsigned char>(0);
    // All validation and allocations precede this non-throwing marker update.
    // Multiple candidates may preflight together; publishing one stales others.
    append_epoch_ = data->epoch;
    return DeferredLayerAppend(std::move(data));
}
bool DeferredLayerEvents::can_commit_append(const DeferredLayerAppend& append) const noexcept {
    return append.data_ && append.data_->epoch
        && append.data_->epoch == append_epoch_;
}
bool DeferredLayerEvents::commit_append(DeferredLayerAppend&& append) noexcept {
    if (!can_commit_append(append)) return false;
    pending_.swap(append.data_->pending);
    pending_bytes_ = append.data_->pending_bytes;
    append_epoch_.reset();
    append.data_.reset();
    return true;
}
const std::vector<ScriptTag>& DeferredLayerEvents::begin_replay() {
    if (replaying_) throw std::logic_error("deferred layer replay is not reentrant");
    if (active_.empty()) {
        active_.swap(pending_);
        active_bytes_ = std::exchange(pending_bytes_, 0);
    }
    replaying_ = true;
    append_epoch_.reset();
    return active_;
}
const std::vector<ScriptTag>& DeferredLayerEvents::begin_replay_lifo() {
    const bool suspended = !active_.empty();
    begin_replay();
    if (!suspended) std::reverse(active_.begin(), active_.end());
    return active_;
}
void DeferredLayerEvents::finish_replay() noexcept {
    active_.clear(); active_bytes_ = 0; replaying_ = false;
    append_epoch_.reset();
}
bool DeferredLayerEvents::suspend_replay(std::size_t attempted) noexcept {
    if (!replaying_ || attempted > active_.size()) return false;
    static_assert(std::is_nothrow_move_assignable_v<ScriptTag>);
    std::size_t consumed_bytes = 0;
    for (std::size_t i = 0; i < attempted; ++i) {
        // These complete blocks were validated before publication. Count their
        // existing strings directly so recovery does not copy an EventRecord.
        const auto& block = active_[i];
        consumed_bytes += block.name.size() + block.source.size();
        for (const auto& field : block.parameters)
            consumed_bytes += field.first.size() + field.second.size();
    }
    active_.erase(active_.begin(), active_.begin() + attempted);
    active_bytes_ -= consumed_bytes;
    replaying_ = false;
    append_epoch_.reset();
    return true;
}
DeferredLayerEventState DeferredLayerEvents::capture_state() const {
    if (replaying_)
        throw std::logic_error("cannot capture an active deferred layer batch");
    return {pending_, active_};
}
void DeferredLayerEvents::restore_state(const DeferredLayerEventState& state) {
    if (replaying_)
        throw std::logic_error("cannot replace an active deferred layer batch");
    if (state.pending.size() > maximum_pending
        || state.suspended.size() > maximum_pending - state.pending.size())
        throw std::length_error("deferred layer event budget exceeded");
    DeferredLayerEvents prepared;
    const auto prepare = [&](const std::vector<ScriptTag>& source,
                             std::vector<ScriptTag>& destination,
                             std::size_t& destination_bytes) {
        destination.reserve(source.size());
        for (const auto& block : source) {
            const auto bytes = block_bytes(block);
            if (bytes > maximum_bytes - prepared.byte_count())
                throw std::length_error("deferred layer event budget exceeded");
            destination.push_back(block);
            destination_bytes += bytes;
        }
    };
    prepare(state.pending, prepared.pending_, prepared.pending_bytes_);
    prepare(state.suspended, prepared.active_, prepared.active_bytes_);
    // Suspended blocks are already in dispatch order. Import neither reverses
    // them nor calls a listener; explicit replay retains the normal consumer.
    swap_payload(prepared);
    append_epoch_.reset();
}
void DeferredLayerEvents::clear() {
    if (replaying_) throw std::logic_error("cannot clear an active deferred layer batch");
    pending_.clear(); active_.clear(); pending_bytes_ = active_bytes_ = 0;
    append_epoch_.reset();
}
} // namespace selenis
