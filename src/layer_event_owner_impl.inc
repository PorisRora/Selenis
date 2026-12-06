// SPDX-License-Identifier: GPL-3.0-or-later
// Private implementation in the layer event module's namespace. Shared cell
// publication and node binding use the same validation/accounting helpers.
namespace {
std::atomic<std::uint64_t> event_metadata_growth{0};
// Only used to establish that a new staging copy still sees the same
// published values. Roster identity alone cannot detect rollback or a
// reentrant holder that is currently busy.
std::atomic<std::uint64_t> event_snapshot_serial{1};
std::atomic<unsigned> active_event_holders{0};
constexpr auto exhausted_event_serial=std::numeric_limits<std::uint64_t>::max();
void advance_event_snapshot_serial() noexcept {
    auto n=event_snapshot_serial.load(std::memory_order_relaxed);
    while (n!=exhausted_event_serial &&
        !event_snapshot_serial.compare_exchange_weak(n,n+1,std::memory_order_relaxed)) {}
}
// Each live immutable value contributes its logical bytes once, even if several
// banks or placements refer to it. A subset of these holders cannot cost more.
// Saturation disables this shortcut. Exact per-bank admission remains available.
std::atomic<std::uint64_t> published_listener_bytes{0};
void replace_published_listener_bytes(std::size_t before, std::size_t after) noexcept {
    if (before == after) return;
    auto total = published_listener_bytes.load(std::memory_order_relaxed);
    while (total != exhausted_event_serial) {
        const auto next = before > total || after >= exhausted_event_serial - (total - before)
            ? exhausted_event_serial : total - before + after;
        if (published_listener_bytes.compare_exchange_weak(total, next, std::memory_order_relaxed)) return;
    }
}
struct EventHolderGuard {
    MutationGuard guard;
    explicit EventHolderGuard(bool& busy):guard(busy) {
        active_event_holders.fetch_add(1,std::memory_order_relaxed);
        advance_event_snapshot_serial();
    }
    ~EventHolderGuard() { active_event_holders.fetch_sub(1,std::memory_order_relaxed); }
};
void account_event_metadata_growth(std::size_t bytes) noexcept {
    constexpr auto maximum=std::numeric_limits<std::uint64_t>::max();
    auto current=event_metadata_growth.load(std::memory_order_relaxed);
    while (current!=maximum) {
        const auto next=bytes>maximum-current ? maximum : current+bytes;
        if (event_metadata_growth.compare_exchange_weak(current,next,std::memory_order_relaxed)) return;
    }
}
}
struct LayerEventHolder::Data {
    struct TrackedValue {
        LayerEventValue value;
        std::weak_ptr<Data> authority;
        TrackedValue(const std::shared_ptr<Data>& owner, LayerEventValue input)
            : value(std::move(input)), authority(owner) {}
        ~TrackedValue();
    };
    static std::shared_ptr<const LayerEventValue> make_value(
            const std::shared_ptr<Data>& owner, LayerEventValue value) {
        auto stored = std::make_shared<TrackedValue>(owner, std::move(value));
        return {stored, &stored->value};
    }
    std::shared_ptr<const LayerEventValue> value;
    std::uint64_t revision = 1;
    mutable bool busy = false;
    std::vector<std::weak_ptr<const LayerEventValue>> retained;
    // The owning immutable value invalidates this before releasing listeners.
    mutable std::size_t payload_cached_bytes = 0;
    mutable bool payload_cache_valid = false;
    std::atomic<bool> payload_dirty{true};
    mutable std::uint64_t listener_payload_revision = 0;
    mutable std::size_t listener_payload_bytes = 0;
    std::size_t listener_bytes_for(const LayerEventValue& selected) const noexcept {
        // Registry overlays and published values have already validated their
        // immutable listeners. Only the actual current value can use this memo;
        // a different staged overlay still supplies its own complete payload.
        if (&selected != value.get()) return unchecked_payload(selected);
        if (listener_payload_revision != revision) {
            listener_payload_bytes = unchecked_payload(selected);
            listener_payload_revision = revision;
        }
        return listener_payload_bytes;
    }
    Data() { retained.reserve(8); }
    ~Data() {
        if (value) replace_published_listener_bytes(listener_bytes_for(*value), 0);
    }
    void exchange_published(std::shared_ptr<const LayerEventValue>& incoming) noexcept {
        if (value->callbacks != incoming->callbacks)
            replace_published_listener_bytes(listener_bytes_for(*value), unchecked_payload(*incoming));
        value.swap(incoming);
    }
};
LayerEventHolder::Data::TrackedValue::~TrackedValue() {
    // Release this temporary authority lease before value/listener destructors
    // can enter external code. A dying Data cannot be resurrected by weak lock.
    if (const auto owner = authority.lock()) owner->payload_dirty.store(true, std::memory_order_release);
}
struct LayerEventEdit::Data {
    std::shared_ptr<LayerEventHolder::Data> owner;
    std::shared_ptr<const LayerEventValue> value;
    std::uint64_t revision = 0;
    bool committed = false;
};
LayerEventEdit::LayerEventEdit() = default;
LayerEventEdit::~LayerEventEdit() = default;
LayerEventEdit::LayerEventEdit(LayerEventEdit&&) noexcept = default;
LayerEventEdit& LayerEventEdit::operator=(LayerEventEdit&&) noexcept = default;
bool LayerEventEdit::committed() const noexcept { return data_ && data_->committed; }
void LayerEventEdit::retire() noexcept { data_.reset(); }
void LayerEventAssignmentRetirement::retire() noexcept {
    for (auto& edit : edits_) edit.retire();
    count_ = 0;
}
LayerEventHolder::LayerEventHolder() : data_(std::make_shared<Data>()) {
    data_->value = Data::make_value(data_, {});
    data_->retained.push_back(data_->value);
    account_event_metadata_growth(sizeof(Data)+data_->retained.capacity()*sizeof(data_->retained.front())
        +sizeof(Data::TrackedValue)+sizeof(LayerEventEdit::Data));
}
LayerEventHolder::~LayerEventHolder() = default;
std::uint64_t LayerEventHolder::revision() const noexcept { return data_->revision; }
bool LayerEventHolder::mutation_active() const noexcept { return data_->busy; }
std::shared_ptr<const LayerEventValue> LayerEventHolder::read() const noexcept { return data_->value; }
bool LayerEventHolder::same_owner(const LayerEventHolder& other) const noexcept { return data_ == other.data_; }
std::uint64_t LayerEventHolder::cumulative_metadata_growth() noexcept {
    return event_metadata_growth.load(std::memory_order_relaxed);
}
std::size_t LayerEventHolder::payload_bytes(std::size_t maximum) const {
    if (data_->payload_cache_valid && !data_->payload_dirty.load(std::memory_order_acquire)
        && data_->payload_cached_bytes <= maximum)
        return data_->payload_cached_bytes;
    // Preserve invalidation during recomputation, including concurrent lease release.
    data_->payload_cache_valid = false;
    data_->payload_dirty.store(false, std::memory_order_release);
    // A smaller caller limit retains the original first-seen charging path.
    const auto bytes = payload_with(nullptr, data_->retained.capacity(), maximum);
    data_->payload_cached_bytes = bytes;
    data_->payload_cache_valid = true;
    return bytes;
}
std::size_t LayerEventHolder::payload_with(const LayerEventValue* extra,
    std::size_t weak_capacity, std::size_t maximum) const {
    std::size_t total = sizeof(Data);
    charge(total, weak_capacity * sizeof(data_->retained.front()), maximum);
    const auto count = data_->retained.size() + static_cast<std::size_t>(extra != nullptr);
    const auto at = [&](std::size_t i, std::shared_ptr<const LayerEventValue>& lease) {
        if (i == data_->retained.size()) return extra;
        lease = data_->retained[i].lock(); return lease.get();
    };
    // The retained-value limit bounds six listeners per value, plus one
    // candidate. First-seen charging order is unchanged; no repeated weak
    // locks or earlier-value scans are needed to deduplicate real identities.
    detail::PointerIdentitySet<2048> listeners(count*6),captures(count*6);
    for (std::size_t i = 0; i < count; ++i) {
        std::shared_ptr<const LayerEventValue> lease;
        const auto value = at(i, lease);
        if (!value) continue;
        charge(total, sizeof(Data::TrackedValue) + sizeof(LayerEventEdit::Data), maximum);
        for (unsigned slot = 0; slot < 6; ++slot) {
            const auto& listener = value->callbacks[slot];
            if (!listener || !listeners.insert(listener.get())) continue;
            charge(total, sizeof(OwnedLayerListener), maximum);
            charge(total, listener->tag.name.capacity(), maximum);
            charge(total, listener->tag.source.capacity(), maximum);
            for (const auto& item : listener->tag.parameters) {
                charge(total, sizeof(item) + 3 * sizeof(void*), maximum);
                charge(total, item.first.capacity(), maximum); charge(total, item.second.capacity(), maximum);
            }
            if (listener->callback) {
                auto bytes = listener->callback.payload_bytes(maximum);
                const auto identity = listener->callback.capture_identity();
                if (identity) {
                    if (captures.insert(identity))
                        charge(total, sizeof(OwnedEventCallback::Function), maximum);
                    else bytes -= listener->callback.declared_capture_bytes();
                }
                charge(total, bytes, maximum);
            }
        }
    }
    return total;
}
LayerEventEdit LayerEventHolder::prepare_value(LayerEventValue value) {
    validate_value(value);
    if (data_->revision == std::numeric_limits<std::uint64_t>::max())
        throw std::length_error("event property revision exhausted");
    // Preparation changes the owned roster and its declared capacity.
    data_->payload_cache_valid = false;
    auto& retained = data_->retained;
    retained.erase(std::remove_if(retained.begin(), retained.end(), [](const auto& item) { return item.expired(); }), retained.end());
    if (retained.size() >= maximum_retained_values)
        throw std::length_error("event property retained value limit exceeded");
    const bool grow = retained.size() == retained.capacity();
    const auto capacity = grow ? std::min(maximum_retained_values, retained.capacity() * 2) : retained.capacity();
    auto peak = payload_with(&value, retained.capacity(), maximum_payload_bytes);
    if (grow) charge(peak, capacity * sizeof(retained.front()), maximum_payload_bytes);
    std::vector<std::weak_ptr<const LayerEventValue>> expanded;
    if (grow) {
        expanded.reserve(capacity);
        if (expanded.capacity() > maximum_retained_values)
            throw std::length_error("event retained capacity exceeds project bounds");
        auto actual_peak = payload_with(&value, retained.capacity(), maximum_payload_bytes);
        charge(actual_peak, expanded.capacity() * sizeof(retained.front()), maximum_payload_bytes);
        peak=actual_peak;
        for (const auto& old : retained) expanded.push_back(old);
    }
    LayerEventEdit edit;
    edit.data_ = std::make_shared<LayerEventEdit::Data>();
    edit.data_->owner = data_; edit.data_->revision = data_->revision;
    edit.data_->value = Data::make_value(data_, std::move(value));
    if (grow) {
        expanded.push_back(edit.data_->value);
        retained.swap(expanded); // All fallible work finished; old capacity retires.
    } else retained.push_back(edit.data_->value);
    // Charging the whole admitted peak deliberately overestimates new storage.
    // Every possible increase is covered; dropping old leases only decreases it.
    account_event_metadata_growth(peak);
    return edit;
}
LayerEventEdit LayerEventHolder::prepare(LayerEventValue value) {
    if (data_->busy) throw std::logic_error("event property preparation cannot reenter target copying");
    return prepare_value(std::move(value));
}
bool LayerEventHolder::can_commit(const LayerEventEdit& edit) const noexcept {
    return !data_->busy && edit.data_ && edit.data_->owner == data_ && !edit.data_->committed
        && edit.data_->value && edit.data_->revision == data_->revision
        && data_->revision != std::numeric_limits<std::uint64_t>::max();
}
bool LayerEventHolder::commit_value(LayerEventEdit&& edit) noexcept {
    if (!edit.data_ || edit.data_->owner != data_ || edit.data_->committed || !edit.data_->value
        || edit.data_->revision != data_->revision || data_->revision == std::numeric_limits<std::uint64_t>::max()) return false;
    advance_event_snapshot_serial();
    data_->exchange_published(edit.data_->value); ++data_->revision; edit.data_->committed = true;
    return true;
}
bool LayerEventHolder::commit(LayerEventEdit&& edit) noexcept {
    return can_commit(edit) && commit_value(std::move(edit));
}
LayerEventEdit LayerEventHolder::stage_rollback() const {
    if (data_->busy) throw std::logic_error("event rollback cannot capture an active edit");
    LayerEventEdit state;
    state.data_ = std::make_shared<LayerEventEdit::Data>();
    state.data_->owner = data_;
    state.data_->value = data_->value;
    state.data_->revision = data_->revision;
    return state;
}
void LayerEventHolder::rollback(LayerEventEdit&& state) noexcept {
    if (data_->busy || !state.data_ || state.data_->owner != data_ || state.data_->committed)
        std::terminate();
    advance_event_snapshot_serial();
    data_->exchange_published(state.data_->value);
    data_->revision = state.data_->revision;
    data_->payload_cache_valid = false;
    data_->listener_payload_revision = 0;
    state.data_->committed = true;
}
void LayerEventHolder::assign_copy(const LayerEventHolder& source, LayerEventAssignmentRetirement& retirement) {
    if (!retirement.empty()) throw std::logic_error("event assignment requires an empty retirement token");
    EventHolderGuard guard(data_->busy);
    std::optional<EventHolderGuard> source_guard;
    if (data_ != source.data_) source_guard.emplace(source.data_->busy);
    const auto original = source.read();
    auto current = *read(); current.state.draggable = original->state.draggable;
    auto prior = prepare_value(std::move(current));
    if (!commit_value(std::move(prior))) throw std::logic_error("event assignment prior state became stale");
    retirement.edits_[retirement.count_++] = std::move(prior);
    for (unsigned slot = 0; slot < 6; ++slot) {
        auto next = *read();
        if (original->callbacks[slot]) {
            auto copied = std::make_shared<OwnedLayerListener>(*original->callbacks[slot]);
            copied->callback = copied->callback.clone(); next.callbacks[slot] = std::move(copied);
        } else next.callbacks[slot].reset();
        next.state.callback_present[slot] = bool(next.callbacks[slot]);
        auto edit = prepare_value(std::move(next));
        if (!commit_value(std::move(edit))) throw std::logic_error("event assignment target became stale");
        retirement.edits_[retirement.count_++] = std::move(edit);
    }
    auto final = *read(); final.state = original->state;
    auto edit = prepare_value(std::move(final));
    if (!commit_value(std::move(edit))) throw std::logic_error("event assignment final state became stale");
    retirement.edits_[retirement.count_++] = std::move(edit);
}
std::shared_ptr<LayerEventHolder> LayerEventHolder::clone() const {
    auto result = std::make_shared<LayerEventHolder>();
    LayerEventAssignmentRetirement retirement; result->assign_copy(*this, retirement);
    return result;
}
