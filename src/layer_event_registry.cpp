// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/layer_event_registry.hpp"
#include "pointer_identity_set.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <exception>
#include <functional>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>
namespace selenis {
namespace {
struct MutationGuard {
    bool& busy;
    explicit MutationGuard(bool& value) : busy(value) {
        if (busy) throw std::logic_error("layer callback copy/retirement cannot reenter mutation");
        busy = true;
    }
    ~MutationGuard() { busy = false; }
};
unsigned index(LayerEventType type) {
    const auto value = static_cast<unsigned>(type);
    if (value >= 6) throw std::invalid_argument("invalid layer event type");
    return value;
}
std::optional<std::string_view> field(const ScriptTag& tag, const char* key) {
    const auto found = tag.parameters.find(key);
    return found == tag.parameters.end() ? std::nullopt : std::optional<std::string_view>(found->second);
}
std::size_t listener_bytes(const ScriptTag& tag) {
    // Expanded listener blocks are not reinterpreted as raw command ingress.
    if (tag.name != "lyevent" || tag.source.size() > 1024 || tag.parameters.size() > 128)
        throw std::length_error("layer listener metadata exceeds project storage bounds");
    (void)engine_charset(static_cast<std::int32_t>(tag.string_charset));
    std::size_t bytes = tag.name.size() + tag.source.size();
    for (const auto& item : tag.parameters) {
        if (item.first.size() > 128 || item.second.size() > 16 * 1024)
            throw std::length_error("layer listener field exceeds project storage bounds");
        const auto addition = item.first.size() + item.second.size();
        if (addition > 64 * 1024 - bytes) throw std::length_error("layer listener bytes exceed project storage bounds");
        bytes += addition;
    }
    return bytes;
}
bool finite(Point point) noexcept { return std::isfinite(point.x) && std::isfinite(point.y); }
std::size_t listener_payload(const OwnedLayerListener& listener) {
    return listener.callback ? listener.callback.payload_bytes(LayerEventHolder::maximum_payload_bytes) : listener_bytes(listener.tag);
}
std::size_t value_payload(const LayerEventValue& value) {
    std::size_t total = 0;
    for (const auto& callback : value.callbacks) if (callback) {
        const auto bytes = listener_payload(*callback);
        if (bytes > LayerEventHolder::maximum_payload_bytes - total) throw std::length_error("event holder listener payload budget exceeded");
        total += bytes;
    }
    return total;
}
void validate_value(const LayerEventValue& value) {
    if (!finite(value.state.drag_start) || !finite(value.state.layer_start)) throw std::invalid_argument("event property contains a non-finite drag origin");
    for (unsigned slot = 0; slot < 6; ++slot) {
        if (value.state.callback_present[slot] != bool(value.callbacks[slot])) throw std::invalid_argument("event property callback presence differs");
        if (value.callbacks[slot] && !value.callbacks[slot]->callback) {
            const auto type = field(value.callbacks[slot]->tag, "type");
            if (!type || parse_layer_event_type(*type) != static_cast<LayerEventType>(slot)) throw std::invalid_argument("event property legacy listener type differs");
        }
    }
    (void)value_payload(value);
}
std::size_t unchecked_payload(const LayerEventValue& value) noexcept {
    // Values passed validate_value; this query cannot allocate or copy targets.
    std::size_t total = 0;
    for (const auto& callback : value.callbacks) if (callback) {
        if (callback->callback) total += callback->callback.payload_bytes(std::numeric_limits<std::size_t>::max());
        else {
            total += callback->tag.name.size() + callback->tag.source.size();
            for (const auto& item : callback->tag.parameters) total += item.first.size() + item.second.size();
        }
    }
    return total;
}
void charge(std::size_t& total, std::size_t amount, std::size_t maximum) {
    if (total > maximum || amount > maximum - total) throw std::length_error("event property metadata budget exceeded");
    total += amount;
}
bool same_tag(const ScriptTag& a, const ScriptTag& b) noexcept {
    return a.name == b.name && a.parameters == b.parameters && a.source == b.source && a.line == b.line
        && a.loader_lua_complete == b.loader_lua_complete && a.event_handler_command == b.event_handler_command
        && a.string_charset == b.string_charset;
}
bool same_callback(const OwnedEventCallback& a, const OwnedEventCallback& b) noexcept {
    if (a.capture_identity() != b.capture_identity() || a.declared_capture_bytes() != b.declared_capture_bytes()
        || bool(a.recipe()) != bool(b.recipe())) return false;
    return !a.recipe() || (a.recipe()->kind == b.recipe()->kind && a.recipe()->name == b.recipe()->name
        && same_tag(a.recipe()->tag, b.recipe()->tag));
}
bool same_coordinate(double a, double b) noexcept { return a == b && (a != 0 || std::signbit(a) == std::signbit(b)); }
bool same_value(const LayerEventValue& a, const LayerEventValue& b) noexcept {
    const auto& x = a.state; const auto& y = b.state;
    if (x.callback_present != y.callback_present || x.enabled != y.enabled || x.previous_hit != y.previous_hit
        || x.draggable != y.draggable || !same_coordinate(x.drag_start.x, y.drag_start.x)
        || !same_coordinate(x.drag_start.y, y.drag_start.y) || !same_coordinate(x.layer_start.x, y.layer_start.x)
        || !same_coordinate(x.layer_start.y, y.layer_start.y)) return false;
    for (unsigned slot = 0; slot < 6; ++slot) {
        if (a.callbacks[slot] == b.callbacks[slot]) continue;
        if (!a.callbacks[slot] || !b.callbacks[slot]) return false;
        const auto& left = *a.callbacks[slot]; const auto& right = *b.callbacks[slot];
        if (left.penetration != right.penetration || !same_tag(left.tag, right.tag)
            || !same_callback(left.callback, right.callback)) return false;
    }
    return true;
}
}
#include "layer_event_owner_impl.inc"
std::optional<LayerEventType> parse_layer_event_type(std::string_view text) noexcept {
    constexpr std::string_view names[] = {"click", "rollover", "rollout", "dragin", "drag", "dragout"};
    for (unsigned value = 0; value < 6; ++value) if (text == names[value]) return static_cast<LayerEventType>(value);
    return {};
}
std::optional<LayerEventMode> parse_layer_event_mode(std::string_view text) noexcept {
    if (text == "init") return LayerEventMode::init;
    if (text == "reset") return LayerEventMode::reset;
    if (text == "enable") return LayerEventMode::enable;
    if (text == "disable") return LayerEventMode::disable;
    return {};
}
bool layer_event_penetration(LayerEventType type, std::optional<std::string_view> value) {
    if (index(type) > 1) return true;
    return value && *value != "0";
}
bool admit_layer_listener(std::array<bool, 2>& once, LayerEventType type, bool penetration, bool suppressed) noexcept {
    const auto slot = static_cast<unsigned>(type);
    if (slot >= 6 || suppressed) return false;
    if (slot < once.size() && !penetration) { if (once[slot]) return false; once[slot] = true; }
    return true;
}
struct LayerEventRegistryEdit::Data {
    struct Participant {
        LayerEventRegistry* registry = nullptr;
        std::shared_ptr<const void> identity;
        std::uint64_t revision = 0;
    };
    std::vector<Participant> participants;
    std::vector<std::pair<std::shared_ptr<LayerEventHolder>, std::uint64_t>> observations;
    std::vector<std::pair<std::shared_ptr<LayerEventHolder>, LayerEventEdit>> writes;
    static std::size_t requested_bytes(std::size_t registries, std::size_t nodes) noexcept {
        // Inputs have already been bounded to at most 64 banks of 4096 nodes.
        return sizeof(Data) + registries * sizeof(Participant) + nodes * (
            sizeof(decltype(observations)::value_type) + sizeof(decltype(writes)::value_type)
            + sizeof(std::pair<std::shared_ptr<LayerEventHolder>, std::shared_ptr<const LayerEventValue>>));
    }
    std::size_t preparation_peak = 0;
    std::uint64_t snapshot_stamp = 0;
    bool committed = false;
};
LayerEventRegistryEdit::LayerEventRegistryEdit() = default;
LayerEventRegistryEdit::~LayerEventRegistryEdit() = default;
LayerEventRegistryEdit::LayerEventRegistryEdit(LayerEventRegistryEdit&&) noexcept = default;
LayerEventRegistryEdit& LayerEventRegistryEdit::operator=(LayerEventRegistryEdit&&) noexcept = default;
bool LayerEventRegistryEdit::committed() const noexcept { return data_ && data_->committed; }
void LayerEventRegistryEdit::retire() noexcept { data_.reset(); }
std::size_t LayerEventRegistryEdit::metadata_bytes() const noexcept {
    return !data_ ? 0 : sizeof(Data) + data_->participants.capacity() * sizeof(Data::Participant)
        + data_->observations.capacity() * sizeof(data_->observations.front())
        + data_->writes.capacity() * sizeof(data_->writes.front());
}
std::size_t LayerEventRegistryEdit::preparation_peak_bytes() const noexcept { return data_ ? data_->preparation_peak : 0; }
struct LayerEventRegistry::BindingAuthority {
    // Shared staging families reserve unique serials, so two divergent copies
    // cannot produce equal versions merely by making one edit each.
    std::uint64_t serial = 1;
};
LayerEventRegistry::LayerEventRegistry(LayerEventRegistryLimits limits)
    : LayerEventRegistry(limits,std::make_shared<BindingAuthority>()) {}
LayerEventRegistry::LayerEventRegistry(LayerEventRegistryLimits limits,std::shared_ptr<BindingAuthority> authority)
    : limits_(limits),binding_authority_(std::move(authority)) {
    if (!limits.max_nodes || limits.max_nodes > maximum_nodes || !limits.max_payload_bytes || limits.max_payload_bytes > maximum_payload_bytes)
        throw std::invalid_argument("invalid layer registry project limits");

}
LayerEventRegistry::LayerEventRegistry(const LayerEventRegistry& other)
    : LayerEventRegistry(other.limits_,other.binding_authority_) {
    if (other.mutating_) throw std::logic_error("layer registry staging cannot reenter target copying");
    nodes_ = other.nodes_; staged_ = true;
    overlay_payload_bytes_=other.overlay_payload_bytes_;
    overlay_payload_valid_=other.staged_ && other.overlay_payload_valid_;
    binding_revision_ = other.binding_revision_;
    if (other.identity_) *identity_=*other.identity_;
    if (!other.staged_) for (auto& node : nodes_) {
        node.second.overlay = node.second.holder->read(); node.second.revision = node.second.holder->revision(); node.second.changed = false;
    }
}
LayerEventRegistry& LayerEventRegistry::operator=(const LayerEventRegistry& other) {
    if (mutating_) throw std::logic_error("layer callback copy cannot replace its registry");
    if (this != &other) { LayerEventRegistry candidate(other); swap(candidate); }
    return *this;
}
LayerEventRegistry::LayerEventRegistry(LayerEventRegistry&& other) noexcept : limits_(other.limits_), identity_(nullptr) {
    if (other.mutating_) return;
    nodes_ = std::move(other.nodes_); retired_ = std::move(other.retired_); identity_ = std::move(other.identity_);
    binding_authority_ = std::move(other.binding_authority_); binding_revision_ = other.binding_revision_;
    revision_ = other.revision_; staged_ = other.staged_;
    overlay_payload_bytes_=other.overlay_payload_bytes_;overlay_payload_valid_=other.overlay_payload_valid_;
    other.nodes_.clear(); other.staged_ = false;other.overlay_payload_valid_=false;
}
LayerEventRegistry& LayerEventRegistry::operator=(LayerEventRegistry&& other) noexcept {
    if (mutating_ || other.mutating_) return *this;
    if (this != &other) {
        mutating_ = true; overlay_payload_valid_=false;
        limits_ = other.limits_; nodes_ = std::move(other.nodes_); retired_ = std::move(other.retired_);
        identity_ = std::move(other.identity_); revision_ = other.revision_; staged_ = other.staged_;
        binding_authority_ = std::move(other.binding_authority_); binding_revision_ = other.binding_revision_;
        overlay_payload_bytes_=other.overlay_payload_bytes_;overlay_payload_valid_=other.overlay_payload_valid_;
        other.nodes_.clear(); other.staged_ = false;other.overlay_payload_valid_=false; mutating_ = false;
    }
    return *this;
}
void LayerEventRegistry::swap(LayerEventRegistry& other) noexcept {
    if (mutating_ || other.mutating_) return;
    using std::swap;
    swap(limits_, other.limits_); nodes_.swap(other.nodes_); retired_.swap(other.retired_);
    identity_.swap(other.identity_); swap(revision_, other.revision_); swap(staged_, other.staged_);
    binding_authority_.swap(other.binding_authority_);swap(binding_revision_,other.binding_revision_);
    swap(overlay_payload_bytes_,other.overlay_payload_bytes_);swap(overlay_payload_valid_,other.overlay_payload_valid_);
}
std::uint64_t LayerEventRegistry::next_binding_revision() noexcept {
    if (!binding_authority_) return std::numeric_limits<std::uint64_t>::max();
    auto& serial=binding_authority_->serial;
    if (serial!=std::numeric_limits<std::uint64_t>::max()) ++serial;
    return serial;
}
OwnedMetadataVersion LayerEventRegistry::prefix_version(SceneNodeId end) const noexcept {
    if (!identity_ || mutating_) return {};
    if (identity_->prefix_end<end) {
        identity_->prefix_end=end;
        identity_->prefix_revision=binding_revision_;
    }
    return {binding_authority_,identity_->prefix_revision};
}
void LayerEventRegistry::mark_binding_change(SceneNodeId first) noexcept {
    binding_revision_=next_binding_revision();
    if (identity_ && first<=identity_->prefix_end) identity_->prefix_revision=binding_revision_;
}
OwnedMetadataVersion LayerEventRegistry::binding_version() const noexcept {
    return mutating_ ? OwnedMetadataVersion{} : OwnedMetadataVersion{binding_authority_,binding_revision_};
}
std::vector<LayerEventRegistry::Node>::iterator LayerEventRegistry::find_node(SceneNodeId node) noexcept {
    const auto found = std::lower_bound(nodes_.begin(), nodes_.end(), node, [](const Node& entry, SceneNodeId id) { return entry.first < id; });
    return found == nodes_.end() || found->first != node ? nodes_.end() : found;
}
std::vector<LayerEventRegistry::Node>::const_iterator LayerEventRegistry::find_node(SceneNodeId node) const noexcept {
    const auto found = std::lower_bound(nodes_.begin(), nodes_.end(), node, [](const Node& entry, SceneNodeId id) { return entry.first < id; });
    return found == nodes_.end() || found->first != node ? nodes_.end() : found;
}
const std::shared_ptr<const LayerEventValue>& LayerEventRegistry::read(const Entry& entry) const noexcept { return staged_ ? entry.overlay : entry.holder->data_->value; }
std::size_t LayerEventRegistry::budget(const Entry* replacing, const LayerEventValue* replacement) const {
    if (staged_ && overlay_payload_valid_) {
        auto total=overlay_payload_bytes_;
        if (replacing && replacement) {
            total-=replacing->holder->data_->listener_bytes_for(*read(*replacing));
            charge(total,value_payload(*replacement),limits_.max_payload_bytes);
        } else charge(total,0,limits_.max_payload_bytes);
        return total;
    }
    std::size_t total=0,selected=0;bool overflow=false;
    detail::PointerIdentitySet<maximum_nodes> holders(nodes_.size());
    for (const auto& node : nodes_) {
        const auto& entry=node.second;
        if (!holders.insert(entry.holder.get())) continue;
        const auto bytes=entry.holder->data_->listener_bytes_for(*read(entry));
        if (bytes>std::numeric_limits<std::size_t>::max()-selected) overflow=true;
        else selected+=bytes;
        charge(total,replacing && replacement && entry.holder==replacing->holder
            ? value_payload(*replacement) : bytes,limits_.max_payload_bytes);
    }
    if (staged_ && !overflow) { overlay_payload_bytes_=selected;overlay_payload_valid_=true; }
    return total;
}
// The bounds govern live identities and retired values. Staging a small
// registry needs storage only for its actual nodes; live writes reserve their
// retirement slot before publishing the shared holder.
static std::size_t event_entry_capacity(std::size_t size, std::size_t maximum) noexcept {
    return std::min(maximum, std::max<std::size_t>(8, size + size / 2 + 1));
}
template<class Value>
static void reserve_one_event_entry(std::vector<Value>& entries,std::size_t maximum) {
    if (entries.size() < entries.capacity()) return;
    entries.reserve(event_entry_capacity(entries.size(), maximum));
}
void LayerEventRegistry::write(Entry& entry, LayerEventValue value) {
    validate_value(value);
    // Capturing previous_hit/drag state publishes a real new value and must
    // still charge this holder's retained snapshots. When no listener changed,
    // the global count proves the smaller live bank fits. A staged overlay can
    // already differ from its live bank, so it always computes its own total.
    const bool admitted = !staged_ && value.callbacks == read(entry)->callbacks
        && published_listener_bytes.load(std::memory_order_relaxed) <= limits_.max_payload_bytes;
    const auto payload = admitted ? std::size_t{} : budget(&entry, &value);
    if (revision_ == std::numeric_limits<std::uint64_t>::max()) throw std::length_error("registry revision exhausted");
    if (staged_) {
        auto next = std::make_shared<const LayerEventValue>(std::move(value));
        overlay_payload_valid_=false;
        for (auto& node : nodes_) if (node.second.holder == entry.holder) { node.second.overlay = next; node.second.changed = true; }
        overlay_payload_bytes_=payload;overlay_payload_valid_=true;
    } else {
        const auto maximum = limits_.max_nodes * 8 + 8;
        if (retired_.size() >= maximum) throw std::length_error("event retirement safe point was not consumed");
        auto edit = entry.holder->prepare_value(std::move(value));
        reserve_one_event_entry(retired_,maximum);
        if (!entry.holder->commit_value(std::move(edit))) throw std::logic_error("ordinary event publication became stale");
        retired_.push_back(std::move(edit));
    }
    ++revision_;
}
bool LayerEventRegistry::contains(SceneNodeId node) const noexcept { return find_node(node) != nodes_.end(); }
std::shared_ptr<LayerEventHolder> LayerEventRegistry::holder(SceneNodeId node) const noexcept {
    const auto found = find_node(node); return found == nodes_.end() ? nullptr : found->second.holder;
}
const LayerEventHolder* LayerEventRegistry::holder_identity(SceneNodeId node) const noexcept {
    const auto found=find_node(node);
    return found==nodes_.end() ? nullptr : found->second.holder.get();
}
bool LayerEventRegistry::attach(SceneNodeId node) {
    if (mutating_ || !binding_authority_ || !node || contains(node) || nodes_.size() >= limits_.max_nodes) return false;
    return bind(node, std::make_shared<LayerEventHolder>());
}
bool LayerEventRegistry::bind_position_owner(SceneNodeId node,std::shared_ptr<LayerEventHolder> owner) {
    if (staged_ || mutating_ || !owner || owner->mutation_active()) return false;
    const auto found=find_node(node);
    if (found==nodes_.end() || found->second.holder->mutation_active()) return false;
    if (found->second.holder==owner) return true;
    // Exchanging existing, callback-free holders adds zero listener bytes
    // regardless of other aliases. Nonempty holders retain normal budget
    // accounting, including independent copies of an owning callback.
    const auto has_listener=[](const LayerEventHolder& holder) {
        const auto value=holder.read();
        return std::any_of(value->callbacks.begin(),value->callbacks.end(),
            [](const auto& callback) { return static_cast<bool>(callback); });
    };
    if (has_listener(*owner) || has_listener(*found->second.holder)) return bind(node,std::move(owner));
    MutationGuard guard(mutating_);
    Entry replacement;
    replacement.holder=std::move(owner);
    replacement.revision=replacement.holder->revision();
    mark_binding_change(node);
    found->second=std::move(replacement);
    overlay_payload_valid_=false;
    ++revision_;
    return true;
}
bool LayerEventRegistry::bind(SceneNodeId node, std::shared_ptr<LayerEventHolder> owner) {
    if (mutating_ || !owner || owner->mutation_active() || !node) return false;
    MutationGuard guard(mutating_);
    auto position = std::lower_bound(nodes_.begin(), nodes_.end(), node, [](const Node& entry, SceneNodeId id) { return entry.first < id; });
    const bool existing = position != nodes_.end() && position->first == node;
    if (existing && position->second.holder == owner) return true;
    if (!existing && (!binding_authority_ || nodes_.size() >= limits_.max_nodes)) return false;
    Entry entry; entry.holder = std::move(owner); entry.revision = entry.holder->revision();
    if (staged_) {
        entry.overlay = entry.holder->read();
        for (const auto& prior : nodes_) if (prior.second.holder == entry.holder) { entry = prior.second; break; }
    }
    const auto added = std::none_of(nodes_.begin(), nodes_.end(), [&](const Node& prior) { return prior.second.holder == entry.holder; })
        ? entry.holder->data_->listener_bytes_for(*read(entry)) : 0;
    const auto credit = existing && std::count_if(nodes_.begin(), nodes_.end(), [&](const Node& prior) {
        return prior.second.holder == position->second.holder; }) == 1
            ? position->second.holder->data_->listener_bytes_for(*read(position->second)) : 0;
    const auto remaining=byte_count()-credit;
    if (remaining>limits_.max_payload_bytes || added>limits_.max_payload_bytes-remaining)
        throw std::length_error("event binding payload budget exceeded");
    if (!existing) {
        const auto index=position-nodes_.begin();
        reserve_one_event_entry(nodes_,limits_.max_nodes);
        position=nodes_.begin()+index;
    }
    overlay_payload_valid_=false;
    mark_binding_change(node);
    if (existing) position->second = std::move(entry);
    else nodes_.insert(position, Node{node, std::move(entry)});
    overlay_payload_bytes_=remaining+added;overlay_payload_valid_=staged_;
    ++revision_; return true;
}
static std::uint64_t idle_event_snapshot_stamp() noexcept {
    if (active_event_holders.load(std::memory_order_relaxed)) return 0;
    const auto epoch = event_snapshot_serial.load(std::memory_order_relaxed);
    return epoch == exhausted_event_serial ? 0 : epoch;
}
std::uint64_t LayerEventRegistry::capture_refresh_stamp(const LayerEventRegistry& published) noexcept {
    return published.staged_ || published.mutating_ ? 0 : idle_event_snapshot_stamp();
}
bool LayerEventRegistry::can_stage_publication_subset(const LayerEventRegistry* next,
        std::size_t available_metadata, std::size_t listener_bytes_per_bank) const noexcept {
    // An init can add at most one validated 64 KiB tag to each selected holder.
    // Count both even when they alias. Near either ceiling the full transaction
    // computes exact shared-holder credit and uses its original failure order.
    const auto published = published_listener_bytes.load(std::memory_order_relaxed);
    const std::size_t banks = next ? 2 : 1;
    const auto fits = [&](const LayerEventRegistry& bank) {
        return capture_refresh_stamp(bank) && published <= bank.limits_.max_payload_bytes
            && listener_bytes_per_bank <= (bank.limits_.max_payload_bytes - published) / banks;
    };
    return fits(*this) && (!next || fits(*next)) &&
        LayerEventRegistryEdit::Data::requested_bytes(banks, nodes_.size() + (next ? next->nodes_.size() : 0))
            <= available_metadata;
}
std::optional<LayerEventRegistry::EmptyRosterEdit> LayerEventRegistry::prepare_empty_roster_change(
        SceneNodeId removed, std::size_t append_count, std::size_t available_metadata,
        const LayerEventRegistry* unchanged_current) const {
    constexpr auto maximum_revision = std::numeric_limits<std::uint64_t>::max();
    const auto stamp = capture_refresh_stamp(*this);
    if (!stamp || !identity_ || !binding_authority_ || !retired_.empty() || append_count > limits_.max_nodes
        || revision_ > maximum_revision - append_count - 1
        || binding_authority_->serial > maximum_revision - append_count - 1
        || !can_stage_publication_subset(unchanged_current, available_metadata, 0))
        return {};

    const auto old = find_node(removed);
    const auto final_size = nodes_.size() - (old != nodes_.end()) + append_count;
    const auto banks = unchanged_current ? 2u : 1u;
    const auto rows = final_size + (unchanged_current ? unchanged_current->nodes_.size() : 0);
    if (final_size > limits_.max_nodes
        || LayerEventRegistryEdit::Data::requested_bytes(banks, rows) > available_metadata)
        return {};

    EmptyRosterEdit edit;
    edit.registry = this;
    edit.identity = identity_;
    edit.revision = revision_;
    edit.snapshot_stamp = stamp;
    edit.removed = removed;
    edit.append_count = append_count;
    // Keep the removed owner alive through publication, including captures
    // that could reenter the Runtime when their final reference is released.
    if (old != nodes_.end()) edit.removed_holder = old->second.holder;
    // The existing text replacement reserve follows its full-bank counterpart.
    // Append retains the live backing until it needs space for an actual node.
    const auto capacity = unchanged_current && final_size <= nodes_.capacity() ? nodes_.capacity()
        : final_size > nodes_.size() ? std::max(final_size, event_entry_capacity(nodes_.size(), limits_.max_nodes))
                                     : nodes_.size();
    edit.replace_storage = nodes_.capacity() != capacity;
    if (edit.replace_storage) {
        edit.storage.reserve(capacity);
        if (edit.storage.capacity() != capacity) return {};
    }
    edit.appended.reserve(append_count);
    return edit;
}
std::optional<LayerEventRegistry::EmptyRosterEdit> LayerEventRegistry::stage_empty_roster_edit(
        const std::vector<SceneNodeId>& removed, SceneNodeId added, std::size_t available_metadata) const {
    if (removed.size() > 1 || (!removed.empty() && removed.front() == scene_root)
        || (added && !nodes_.empty() && added <= nodes_.back().first)) return {};
    auto edit = prepare_empty_roster_change(removed.empty() ? scene_root : removed.front(),
                                            added != scene_root, available_metadata);
    if (edit && added) {
        Entry entry;
        entry.holder = std::make_shared<LayerEventHolder>();
        entry.revision = entry.holder->revision();
        edit->appended.emplace_back(added, std::move(entry));
    }
    return edit;
}
bool LayerEventRegistry::fill_empty_roster_append(EmptyRosterEdit& edit,
        const LayerEventRegistry& additions) const noexcept {
    if (edit.registry != this || !edit.appended.empty() || edit.removed
        || !additions.staged_ || additions.mutating_ || additions.nodes_.empty()
        || edit.append_count != additions.nodes_.size() || edit.appended.capacity() < edit.append_count
        || (!nodes_.empty() && additions.nodes_.front().first <= nodes_.back().first)) return false;
    for (const auto& row : additions.nodes_) {
        const auto& entry = row.second;
        if (!entry.holder || entry.changed || entry.holder->mutation_active()
            || entry.revision != entry.holder->revision() || entry.overlay != entry.holder->read()
            || entry.holder->data_->listener_bytes_for(*entry.overlay)) return false;
        edit.appended.emplace_back(row.first, Entry{entry.holder, {}, entry.revision, false});
    }
    return true;
}
bool LayerEventRegistry::can_commit_empty_roster_edit(const EmptyRosterEdit& edit) const noexcept {
    constexpr auto maximum_revision = std::numeric_limits<std::uint64_t>::max();
    return edit.registry == this && edit.identity == identity_ && edit.revision == revision_
        && edit.appended.size() == edit.append_count
        && binding_authority_ && binding_authority_->serial <= maximum_revision - edit.appended.size() - 1
        && retired_.empty() && edit.snapshot_stamp == capture_refresh_stamp(*this);
}
void LayerEventRegistry::commit_empty_roster_edit(EmptyRosterEdit& edit) noexcept {
    static_assert(std::is_nothrow_move_constructible_v<Node> && std::is_nothrow_move_assignable_v<Node>);
    // The Runtime checks the global holder stamp before its first write.
    // Its remaining commits are serial and do not mutate these event cells.
    if (edit.registry != this || edit.identity != identity_ || edit.revision != revision_
        || staged_ || mutating_ || !retired_.empty()) std::terminate();
    mutating_ = true;
    if (edit.replace_storage) {
        for (auto& node : nodes_)
            if (node.first != edit.removed) edit.storage.push_back(std::move(node));
        nodes_.swap(edit.storage);
    } else if (const auto removed = find_node(edit.removed); removed != nodes_.end()) {
        nodes_.erase(removed);
    }
    if (edit.removed) mark_binding_change(edit.removed);
    else binding_revision_ = next_binding_revision();
    ++revision_;
    for (auto& row : edit.appended) {
        const auto id = row.first;
        nodes_.push_back(std::move(row));
        mark_binding_change(id);
        ++revision_;
    }
    // Full publication replaces the previous bank's empty retirement storage.
    std::vector<LayerEventEdit>{}.swap(retired_);
    overlay_payload_valid_ = false;
    edit.registry = nullptr;
    mutating_ = false;
}
LayerEventRegistry LayerEventRegistry::stage_publication_subset(SceneNodeId target) const {
    // Private to the serial Runtime tag transaction. It invokes no handler or
    // target-copy callback. This overlay is never swapped into a live bank.
    LayerEventRegistry selected(limits_, binding_authority_);
    selected.staged_ = true;
    const auto row = find_node(target);
    if (row != nodes_.end()) {
        const auto& holder = row->second.holder;
        selected.nodes_.emplace_back(target, Entry{holder, holder->read(), holder->revision(), false});
    }
    return selected;
}
LayerEventRegistry LayerEventRegistry::stage_mode_subset(std::vector<const LayerEventHolder*> targets) const {
    // Group enable/disable only changes flags on existing holders. Keep all
    // aliases of those holders in registry order. This preserves first-write
    // order and conflicts even if the first ID lies outside the group.
    LayerEventRegistry selected(limits_, binding_authority_);
    selected.staged_ = true;
    if (targets.empty()) return selected;
    const std::less<const LayerEventHolder*> before;
    std::sort(targets.begin(), targets.end(), before);
    selected.nodes_.reserve(targets.size());
    for (const auto& row : nodes_) {
        const auto& holder = row.second.holder;
        if (std::binary_search(targets.begin(), targets.end(), holder.get(), before))
            selected.nodes_.emplace_back(row.first, Entry{holder, holder->read(), holder->revision(), false});
    }
    return selected;
}
bool LayerEventRegistry::prepare_refresh_bindings(const LayerEventRegistry& source,RefreshBindings& cache,
        std::uint64_t stamp) const noexcept {
    if (!stamp || mutating_ || source.staged_ || source.mutating_ || nodes_.size()<16
        || stamp!=event_snapshot_serial.load(std::memory_order_relaxed)) return false;
    // No ID above the last CURRENT placement can participate in this join.
    // A growing NEXT roster retains the certified prefix until a binding
    // inside it changes. A larger CURRENT extends the prefix from full state.
    const auto end=source.nodes_.empty()?SceneNodeId{}:source.nodes_.back().first;
    const auto pending=prefix_version(end), current=source.binding_version();
    if (!pending.cacheable() || !current.cacheable()) return false;
    if (cache.pending.same_as(pending) && cache.current.same_as(current)) return true;
    cache.words={};
    auto it=source.nodes_.begin();
    for (const auto& row:nodes_) {
        while (it!=source.nodes_.end() && it->first<row.first) ++it;
        if (it==source.nodes_.end()) break;
        if (it->first!=row.first) continue;
        if (it->second.holder!=row.second.holder) continue;
        const auto block=row.first/64;
        auto& word=cache.words[block%cache.words.size()];
        if (word.bits && word.block!=block) continue;
        word.block=block;
        word.bits|=std::uint64_t{1}<<(row.first%64);
    }
    cache.pending=pending;cache.current=current;
    return true;
}
bool LayerEventRegistry::share_during_refresh(SceneNodeId id,const LayerEventRegistry& source,
        const RefreshBindings& cache,std::uint64_t& stamp) {
    if (stamp && stamp==event_snapshot_serial.load(std::memory_order_relaxed) && cache.contains(id)) {
        // The freshly staged overlay was captured from this same live holder.
        // Reproduce the staged revision change even when its value is equal.
        ++revision_;
        return true;
    }
    const auto previous=binding_revision_;
    const auto shared=share_node_from(id,source);
    if (binding_revision_!=previous) stamp=0; // An alias may have been rebound.
    return shared;
}
bool LayerEventRegistry::share_node_from(SceneNodeId node, const LayerEventRegistry& source) {
    if (mutating_ || source.mutating_) return false;
    const auto found = source.find_node(node); if (found == source.nodes_.end()) return false;
    if (this == &source) return true;
    const auto& selected = source.read(found->second);
    const auto source_revision = source.staged_ ? found->second.revision : found->second.holder->revision();
    const bool source_changed = source.staged_ && found->second.changed;
    const auto existing = find_node(node);
    if (staged_ && existing != nodes_.end() && existing->second.holder == found->second.holder
        && !existing->second.holder->mutation_active()
        && existing->second.overlay == selected && existing->second.revision == source_revision
        && existing->second.changed == source_changed) {
        // Every writer/bind keeps aliases of a holder on the same overlay.
        // Preserve the usual revision bump without rescanning those aliases
        // when this exact source value is already selected.
        ++revision_;
        return true;
    }
    const auto value=selected;
    if (!bind(node, found->second.holder)) return false;
    if (staged_) {
        auto& entry = require_node(node);
        overlay_payload_valid_=false;
        for (auto& alias : nodes_) if (alias.second.holder == entry.holder) {
            alias.second.overlay = value; alias.second.revision = source_revision; alias.second.changed = source_changed;
        }
        overlay_payload_valid_=false;
        ++revision_;
    }
    return true;
}
void LayerEventRegistry::erase_nodes(const std::vector<SceneNodeId>& nodes) noexcept {
    if (mutating_) return;
    mutating_ = true;
    if (!nodes.empty()) mark_binding_change(*std::min_element(nodes.begin(),nodes.end()));
    else binding_revision_=next_binding_revision();
    overlay_payload_valid_=false;
    for (const auto node : nodes) { const auto found = find_node(node); if (found != nodes_.end()) nodes_.erase(found); }
    overlay_payload_valid_=false;
    ++revision_; mutating_ = false;
}
void LayerEventRegistry::clear() noexcept {
    if (mutating_) return;
    mutating_=true;mark_binding_change(0);overlay_payload_valid_=false;
    nodes_.clear();overlay_payload_bytes_=0;overlay_payload_valid_=staged_;
    ++revision_;mutating_=false;
}
void LayerEventRegistry::retire_edits() noexcept { if (!mutating_) { mutating_ = true; retired_.clear(); mutating_ = false; } }
LayerEventRegistry::Entry& LayerEventRegistry::require_node(SceneNodeId node) {
    const auto found = find_node(node); if (found == nodes_.end()) throw std::invalid_argument("layer registry identity is not attached");
    return found->second;
}
std::size_t LayerEventRegistry::callback_count() const noexcept {
    std::size_t count = 0;
    detail::PointerIdentitySet<maximum_nodes> holders(nodes_.size());
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        if (holders.insert(nodes_[i].second.holder.get()))
            for (const auto& callback : read(nodes_[i].second)->callbacks) if (callback) ++count;
    }
    return count;
}
std::size_t LayerEventRegistry::byte_count() const noexcept {
    if (staged_ && overlay_payload_valid_) return overlay_payload_bytes_;
    std::size_t bytes=0;bool overflow=false;
    detail::PointerIdentitySet<maximum_nodes> holders(nodes_.size());
    for (const auto& node : nodes_) if (holders.insert(node.second.holder.get())) {
        const auto added=node.second.holder->data_->listener_bytes_for(*read(node.second));
        if (added>std::numeric_limits<std::size_t>::max()-bytes) overflow=true;
        bytes+=added;
    }
    if (staged_ && !overflow) { overlay_payload_bytes_=bytes;overlay_payload_valid_=true; }
    // Independent live holders can grow outside this registry's quota. Never
    // wrap such an aggregate into apparent free credit on a narrow size_t.
    return overflow ? std::numeric_limits<std::size_t>::max() : bytes;
}
std::size_t LayerEventRegistry::metadata_bytes() const noexcept {
    return sizeof(*this) + sizeof(Identity) + sizeof(BindingAuthority) + nodes_.capacity() * sizeof(Node)
        + retired_.capacity() * sizeof(LayerEventEdit);
}
LayerEventRegistryEdit LayerEventRegistry::prepare_publication() {
    return prepare_publications({this});
}
bool LayerEventRegistry::can_commit_publication(const LayerEventRegistryEdit& edit) const noexcept {
    if (!edit.data_ || !std::any_of(edit.data_->participants.begin(), edit.data_->participants.end(),
        [&](const auto& item) { return item.registry == this; })) return false;
    return can_commit_publications(edit);
}
bool LayerEventRegistry::commit_publication(LayerEventRegistryEdit&& edit) noexcept {
    return can_commit_publication(edit) && commit_publications(std::move(edit));
}
LayerEventRegistryEdit LayerEventRegistry::prepare_publications(const std::vector<LayerEventRegistry*>& registries,
    std::size_t maximum_metadata) {
    return prepare_publications(registries, maximum_metadata, false);
}
LayerEventRegistryEdit LayerEventRegistry::prepare_publications(const std::vector<LayerEventRegistry*>& registries,
    std::size_t maximum_metadata, bool serial_candidates) {
    if (registries.empty() || registries.size() > 64) throw std::length_error("event publication participant count exceeds project bounds");
    constexpr auto maximum_count = maximum_nodes * 64;
    std::size_t count = 0;
    for (const auto* registry : registries) {
        if (!registry || registry->nodes_.size() > maximum_nodes || registry->nodes_.size() > maximum_count - count)
            throw std::length_error("event publication node count exceeds project bounds");
        count += registry->nodes_.size();
    }
    if (LayerEventRegistryEdit::Data::requested_bytes(registries.size(), count) > maximum_metadata)
        throw std::length_error("event property metadata budget exceeded");
    LayerEventRegistryEdit edit; edit.data_ = std::make_shared<LayerEventRegistryEdit::Data>();
    auto& participants = edit.data_->participants;
    participants.reserve(registries.size());
    const auto register_bank = [&](LayerEventRegistry* registry) {
        if (std::any_of(participants.begin(), participants.end(),
            [&](const auto& item) { return item.registry == registry; })) return false;
        participants.push_back({registry, registry->identity_, registry->revision_});
        return true;
    };
    const auto stamp = serial_candidates ? idle_event_snapshot_stamp() : 0;
    if (stamp && std::all_of(registries.begin(), registries.end(), [](const auto* registry) {
            if (!registry->staged_ || registry->mutating_
                || published_listener_bytes.load(std::memory_order_relaxed) > registry->limits_.max_payload_bytes)
                return false;
            // The exact published values are covered by the global listener
            // bound. A staged value, including a recomputed equal revision,
            // needs the original ordered per-bank admission.
            return std::all_of(registry->nodes_.begin(), registry->nodes_.end(), [](const auto& node) {
                const auto& entry = node.second;
                return !entry.changed && !entry.holder->mutation_active()
                    && entry.revision == entry.holder->revision()
                    && entry.overlay == entry.holder->data_->value;
            });
        }) && stamp == idle_event_snapshot_stamp()) {
        if (participants.capacity() > 64 || edit.metadata_bytes() > maximum_metadata)
            throw std::length_error("event publication actual capacity exceeds project bounds");
        for (auto* registry : registries) register_bank(registry);
        edit.data_->preparation_peak = edit.metadata_bytes();
        edit.data_->snapshot_stamp = stamp;
        return edit;
    }
    std::vector<std::pair<std::shared_ptr<LayerEventHolder>, std::shared_ptr<const LayerEventValue>>> intents;
    edit.data_->observations.reserve(count); intents.reserve(count);
    if (edit.data_->participants.capacity() > 64 || edit.data_->observations.capacity() > maximum_count
        || edit.data_->writes.capacity() > maximum_count || intents.capacity() > maximum_count)
        throw std::length_error("event publication actual capacity exceeds project bounds");
    auto actual_peak = edit.metadata_bytes();
    charge(actual_peak, intents.capacity() * sizeof(intents.front()), maximum_metadata);
    edit.data_->preparation_peak = actual_peak;
    for (auto* registry : registries) {
        if (!registry || registry->mutating_ || !registry->staged_)
            throw std::logic_error("event publication requires idle staging registries");
        if (!register_bank(registry)) continue;
        registry->budget();
        for (const auto& node : registry->nodes_) {
            const auto& entry = node.second;
            if (entry.holder->revision() != entry.revision || entry.holder->mutation_active())
                throw std::logic_error("event candidate property revision became stale");
            edit.data_->observations.emplace_back(entry.holder, entry.revision);
            if (!entry.changed) continue;
            const auto intent = std::find_if(intents.begin(), intents.end(), [&](const auto& item) { return item.first == entry.holder; });
            if (intent == intents.end()) intents.emplace_back(entry.holder, entry.overlay);
            else if (!same_value(*intent->second, *entry.overlay))
                throw std::logic_error("event banks contain conflicting writes to the same property");
        }
    }
    // Keep the complete ordered roster, including aliases. Every entry was
    // checked against its live holder before any fallible target preparation;
    // contradictory revisions therefore already reject in that same loop.
    // Checking aliases again at commit needs no sort or separate identity map.
    // Validation observes the complete roster, but only changed holders
    // need old-value retirement storage. The conservative pre-admission above
    // still covers full-roster observations, intents and possible writes.
    edit.data_->writes.reserve(intents.size());
    if (edit.data_->writes.capacity() > maximum_count)
        throw std::length_error("event publication actual capacity exceeds project bounds");
    actual_peak = edit.metadata_bytes();
    charge(actual_peak, intents.capacity() * sizeof(intents.front()), maximum_metadata);
    edit.data_->preparation_peak = actual_peak;
    // All conflict/revision/admission checks precede holder preparation.
    for (const auto& intent : intents) edit.data_->writes.emplace_back(intent.first, intent.first->prepare(*intent.second));
    return edit;
}
bool LayerEventRegistry::can_commit_publications(const LayerEventRegistryEdit& edit) noexcept {
    if (!edit.data_ || edit.data_->committed) return false;
    for (const auto& item : edit.data_->participants) {
        const auto* registry = item.registry;
        if (!registry || registry->mutating_ || !registry->staged_ || registry->identity_ != item.identity
            || registry->revision_ != item.revision) return false;
    }
    if (const auto stamp = edit.data_->snapshot_stamp) {
        if (stamp == idle_event_snapshot_stamp()) return true;
        // An unrelated holder can advance the process-wide stamp. Recheck
        // the still-owned candidate rosters with the original revision rule.
        for (const auto& item : edit.data_->participants)
            for (const auto& node : item.registry->nodes_)
                if (node.second.holder->revision() != node.second.revision
                    || node.second.holder->mutation_active()) return false;
        return true;
    }
    for (const auto& item : edit.data_->observations)
        if (item.first->revision() != item.second || item.first->mutation_active()) return false;
    for (const auto& write : edit.data_->writes) if (!write.first->can_commit(write.second)) return false;
    return true;
}
bool LayerEventRegistry::commit_publications(LayerEventRegistryEdit&& edit) noexcept {
    if (!can_commit_publications(edit)) return false;
    for (auto& write : edit.data_->writes) (void)write.first->commit(std::move(write.second));
    for (auto& participant : edit.data_->participants) {
        auto& registry = *participant.registry;
        registry.overlay_payload_valid_=false;
        for (auto& node : registry.nodes_) {
            node.second.overlay.reset(); node.second.changed = false; node.second.revision = node.second.holder->revision();
        }
        registry.staged_ = false;registry.overlay_payload_valid_=false;
    }
    edit.data_->committed = true;
    // Each observed holder is still strongly held by a participant's nodes_.
    // No registry nodes were erased or callbacks invoked during this commit,
    // so releasing validation leases cannot destroy the last holder here.
    // Real writes retain their old LayerEventEdit values/captures until the
    // embedding's unchanged outer serial retirement point.
    decltype(edit.data_->observations){}.swap(edit.data_->observations);
    decltype(edit.data_->participants){}.swap(edit.data_->participants);
    return true;
}
void LayerEventRegistry::copy_bindings_for_rollback(const LayerEventRegistry& source) {
    if (source.staged_ || source.mutating_ || staged_ || mutating_)
        throw std::logic_error("layer event rollback requires a published registry");
    nodes_ = source.nodes_;
    limits_ = source.limits_;
    binding_authority_ = source.binding_authority_;
    binding_revision_ = source.binding_revision_;
    if (identity_ && source.identity_) *identity_=*source.identity_;
    overlay_payload_valid_ = false;
}
LayerEventRegistrySnapshot LayerEventRegistry::snapshot() const {
    LayerEventRegistrySnapshot result; result.nodes.reserve(nodes_.size());
    for (const auto& node : nodes_) {
        const auto value = read(node.second); LayerEventNodeSnapshot saved; saved.node = node.first; saved.state = value->state;
        for (unsigned slot = 0; slot < types; ++slot) if (value->callbacks[slot]) {
            if (value->callbacks[slot]->callback) throw std::invalid_argument("generic layer callback is not encoded by the current snapshot schema");
            saved.callbacks[slot] = *value->callbacks[slot];
        }
        result.nodes.push_back(std::move(saved));
    }
    return result;
}
void LayerEventRegistry::restore_snapshot(const LayerEventRegistrySnapshot& snapshot) {
    if (mutating_) throw std::logic_error("layer callback copy cannot restore its live registry");
    if (snapshot.nodes.size() > limits_.max_nodes) throw std::length_error("layer registry snapshot node budget exceeded");
    LayerEventRegistry candidate(limits_); SceneNodeId previous = scene_root;
    for (const auto& saved : snapshot.nodes) {
        if (!saved.node || saved.node <= previous) throw std::invalid_argument("layer registry snapshot identity is invalid");
        previous = saved.node; auto owner = std::make_shared<LayerEventHolder>(); LayerEventValue value; value.state = saved.state;
        for (unsigned slot = 0; slot < types; ++slot) if (saved.callbacks[slot]) {
            if (saved.callbacks[slot]->callback) throw std::invalid_argument("generic layer callback is not encoded by the current snapshot schema");
            value.callbacks[slot] = std::make_shared<const OwnedLayerListener>(*saved.callbacks[slot]);
        }
        auto edit = owner->prepare(std::move(value));
        if (!owner->commit(std::move(edit))) throw std::logic_error("isolated restored event property became stale");
        candidate.bind(saved.node, std::move(owner));
    }
    swap(candidate);
}
bool LayerEventRegistry::has_active_dragging() const noexcept {
    for (const auto& node : nodes_) { const auto& value = read(node.second); const auto& state = value->state;
        if (state.draggable && (state.drag_start.x != -1 || state.drag_start.y != -1)) return true; }
    return false;
}
bool LayerEventRegistry::has_generic_callbacks() const noexcept {
    for (const auto& node : nodes_) { const auto& value = read(node.second);
        for (const auto& callback : value->callbacks) if (callback && callback->callback) return true; }
    return false;
}
bool LayerEventRegistry::copy_node_from(SceneNodeId node, const LayerEventRegistry& source) {
    MutationGuard guard(mutating_); std::optional<MutationGuard> source_guard;
    if (this != &source) source_guard.emplace(source.mutating_);
    const auto source_node = source.find_node(node); if (source_node == source.nodes_.end()) return false;
    if (this == &source) return true;
    const auto destination = find_node(node);
    const bool inserting = destination == nodes_.end();
    if (inserting && (!binding_authority_ || nodes_.size() >= limits_.max_nodes))
        throw std::length_error("layer registry node capacity exceeded");
    const auto value = source.read(source_node->second); EventHolderGuard cell_guard(source_node->second.holder->data_->busy);
    auto copy = std::make_shared<LayerEventHolder>(); auto copied = *value;
    for (unsigned slot = 0; slot < types; ++slot) if (value->callbacks[slot]) {
        auto callback = std::make_shared<OwnedLayerListener>(*value->callbacks[slot]);
        callback->callback = callback->callback.clone(); copied.callbacks[slot] = std::move(callback);
    }
    auto edit = copy->prepare(std::move(copied));
    if (!copy->commit(std::move(edit))) throw std::logic_error("node clone event property became stale");
    Entry entry; entry.holder = copy; entry.revision = copy->revision(); if (staged_) entry.overlay = copy->read();
    const auto old = destination == nodes_.end() ? 0 : unchecked_payload(*read(destination->second));
    const bool old_unique = destination != nodes_.end() && std::count_if(nodes_.begin(), nodes_.end(), [&](const Node& bound) {
        return bound.second.holder == destination->second.holder; }) == 1;
    const auto base = byte_count(); const auto added = unchecked_payload(*copy->read());
    const auto remaining=base-(old_unique ? old : 0);
    if (remaining>limits_.max_payload_bytes || added>limits_.max_payload_bytes-remaining)
        throw std::length_error("layer registry listener payload budget exceeded");
    if (inserting) reserve_one_event_entry(nodes_,limits_.max_nodes);
    overlay_payload_valid_=false;
    mark_binding_change(node);
    if (!inserting) destination->second = std::move(entry);
    else nodes_.insert(std::lower_bound(nodes_.begin(), nodes_.end(), node, [](const Node& item, SceneNodeId id) { return item.first < id; }), Node{node, std::move(entry)});
    overlay_payload_bytes_=remaining+added;overlay_payload_valid_=staged_;
    ++revision_; return true;
}
bool LayerEventRegistry::needs_rollout_seed(SceneNodeId node, LayerEventType type, bool visible) const {
    const auto slot = index(type); const auto found = find_node(node); if (found == nodes_.end()) return false;
    const auto& value = read(found->second);
    return slot == 2 && visible && !value->state.draggable && std::none_of(value->callbacks.begin(), value->callbacks.end(), [](const auto& callback) { return bool(callback); });
}
bool LayerEventRegistry::set_listener(SceneNodeId node, LayerEventType type, const OwnedEventCallback& callback, bool penetration, LayerEventWriteContext context) {
    MutationGuard guard(mutating_); const auto slot = static_cast<unsigned>(type); if (slot >= types) return false;
    const auto found = find_node(node); if (found == nodes_.end()) return false;
    EventHolderGuard cell_guard(found->second.holder->data_->busy);
    if (needs_rollout_seed(node, type, context.visible)) {
        if (!context.current_hit) throw std::invalid_argument("generic rollout write requires the cached owner hit");
        auto prior = *read(found->second); prior.state.previous_hit = *context.current_hit;
        write(found->second, std::move(prior)); // Native direct prior-hit precedes target-copy failure.
    }
    auto value = *read(found->second);
    if (callback) {
        auto listener = std::make_shared<OwnedLayerListener>(); listener->penetration = penetration;
        (void)callback.payload_bytes(limits_.max_payload_bytes);
        listener->callback = callback.clone(); value.callbacks[slot] = std::move(listener);
    } else value.callbacks[slot].reset();
    value.state.callback_present[slot] = bool(value.callbacks[slot]); write(found->second, std::move(value)); return true;
}
std::optional<OwnedLayerListener> LayerEventRegistry::copy_listener(SceneNodeId node, LayerEventType type) const {
    MutationGuard guard(mutating_); const auto slot = static_cast<unsigned>(type); if (slot >= types) return {};
    const auto found = find_node(node); if (found == nodes_.end()) return {};
    EventHolderGuard cell_guard(found->second.holder->data_->busy); const auto value = read(found->second);
    if (!value->callbacks[slot]) return {};
    auto result = *value->callbacks[slot]; result.callback = result.callback.clone(); return result;
}
bool LayerEventRegistry::apply(SceneNodeId node, const ScriptTag& tag, LayerEventWriteContext context) {
    MutationGuard guard(mutating_); const auto found = find_node(node); if (found == nodes_.end() || tag.name != "lyevent") return false;
    const auto type_text = field(tag, "type"), mode_text = field(tag, "mode"); if (!type_text || !mode_text) return false;
    const auto type = parse_layer_event_type(*type_text); const auto mode = parse_layer_event_mode(*mode_text); if (!type || !mode) return false;
    EventHolderGuard cell_guard(found->second.holder->data_->busy); const auto slot = index(*type); auto value = *read(found->second);
    if (*mode == LayerEventMode::enable || *mode == LayerEventMode::disable) {
        value.state.enabled[slot] = *mode == LayerEventMode::enable; write(found->second, std::move(value)); return true;
    }
    const bool seed = needs_rollout_seed(node, *type, context.visible);
    if (seed && !context.current_hit) throw std::invalid_argument("rollout listener write requires an owner-sampled current hit");
    if (*mode == LayerEventMode::init) {
        (void)listener_bytes(tag); value.callbacks[slot] = std::make_shared<const OwnedLayerListener>(OwnedLayerListener{
            tag, layer_event_penetration(*type, field(tag, "penetration")), {}});
    } else value.callbacks[slot].reset();
    value.state.callback_present[slot] = bool(value.callbacks[slot]);
    if (context.enable_after_listener_write) value.state.enabled[slot] = true;
    if (seed) value.state.previous_hit = *context.current_hit;
    write(found->second, std::move(value)); return true;
}
bool LayerEventRegistry::set_mode(SceneNodeId node, LayerEventType type, bool enabled) {
    if (mutating_ || static_cast<unsigned>(type) >= types) return false;
    const auto found = find_node(node); if (found == nodes_.end() || found->second.holder->mutation_active()) return false;
    auto value = *read(found->second); value.state.enabled[static_cast<unsigned>(type)] = enabled;
    MutationGuard guard(mutating_); write(found->second, std::move(value)); return true;
}
bool LayerEventRegistry::needs_visibility_seed(SceneNodeId node, bool was_visible, bool visible) const noexcept {
    const auto found = find_node(node); return found != nodes_.end() && !was_visible && visible && read(found->second)->state.callback_present[2];
}
void LayerEventRegistry::visibility_changed(SceneNodeId node, bool was_visible, bool visible, std::optional<bool> current_hit) {
    MutationGuard guard(mutating_); auto& entry = require_node(node); EventHolderGuard cell_guard(entry.holder->data_->busy);
    if (!needs_visibility_seed(node, was_visible, visible)) return;
    if (!current_hit) throw std::invalid_argument("visible rollout layer requires an owner-sampled current hit");
    auto value = *read(entry); value.state.previous_hit = *current_hit; write(entry, std::move(value));
}
std::optional<LayerEventNodeState> LayerEventRegistry::state(SceneNodeId node) const noexcept {
    const auto found = find_node(node); return found == nodes_.end() ? std::nullopt : std::optional<LayerEventNodeState>(read(found->second)->state);
}
std::optional<OwnedLayerListener> LayerEventRegistry::copy_enabled_listener(SceneNodeId node, LayerEventType type) const {
    const auto slot = index(type); const auto found = find_node(node); if (found == nodes_.end()) return {};
    const auto value = read(found->second);
    return value->state.enabled[slot] && value->callbacks[slot] ? std::optional<OwnedLayerListener>(*value->callbacks[slot]) : std::nullopt;
}
bool LayerEventRegistry::producer_active(SceneNodeId node) const noexcept {
    const auto found = find_node(node); if (found == nodes_.end()) return false;
    const auto& state = read(found->second)->state;
    if (state.draggable) return true;
    for (unsigned slot = 0; slot < 3; ++slot) if (state.enabled[slot] && state.callback_present[slot]) return true;
    return false;
}
bool LayerEventRegistry::set_previous_hit(SceneNodeId node, bool hit) {
    if (mutating_) return false;
    const auto found = find_node(node); if (found == nodes_.end() || found->second.holder->mutation_active()) return false;
    auto value = *read(found->second); value.state.previous_hit = hit;
    MutationGuard guard(mutating_); write(found->second, std::move(value)); return true;
}
bool LayerEventRegistry::set_draggable(SceneNodeId node, bool enabled) {
    if (mutating_) return false;
    const auto found = find_node(node); if (found == nodes_.end() || found->second.holder->mutation_active()) return false;
    auto value = *read(found->second); value.state.draggable = enabled;
    MutationGuard guard(mutating_); write(found->second, std::move(value)); return true;
}
void LayerEventRegistry::record_drag_origin(SceneNodeId node, Point pointer, Point layer_position) {
    MutationGuard guard(mutating_); auto& entry = require_node(node); EventHolderGuard cell_guard(entry.holder->data_->busy);
    if (!finite(pointer) || !finite(layer_position)) throw std::invalid_argument("non-finite drag origin outside project subset");
    auto value = *read(entry); value.state.drag_start = pointer; value.state.layer_start = layer_position; write(entry, std::move(value));
}
void LayerEventRegistry::clear_drag_origin(SceneNodeId node) {
    MutationGuard guard(mutating_); auto& entry = require_node(node); EventHolderGuard cell_guard(entry.holder->data_->busy);
    auto value = *read(entry); value.state.drag_start = {-1, -1}; write(entry, std::move(value));
}
} // namespace selenis
