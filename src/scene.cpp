// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/scene.hpp"
#include "borrowed_draw_validation.hpp"
#include "scene_node_state.hpp"
#include "immutable_scene_envelope.hpp"
#include "pointer_identity_set.hpp"
#include "selenis/layer_shaders.hpp"
#include "selenis/cpu_renderer.hpp"
#include "selenis/ordinary_mask_transition.hpp"
#include "selenis/ordinary_layer_cache.hpp"
#include "selenis/layer_matrix_cache.hpp"
#include "selenis/surface_source_owner.hpp"
#include "selenis/surfaces.hpp"
#include "borrowed_pointer_set.hpp"
#include <algorithm>
#include <atomic>
#include <cfenv>
#include <array>
#include <cstring>
#include <type_traits>
#include <cmath>
#include <limits>
#include <iterator>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

namespace selenis {
// Actual ordinary Group render state. A completed output owns its mutable
// source independently of the optional raster reuse cache. It is not an
// ordinary transformed-foreground GetCache or a native GPU handle.
struct SceneIntermediateAllocationState {
    unsigned width = 0, height = 0, raw_format = 2;
    std::uint64_t revision = 0;
    std::shared_ptr<SurfaceSourceOwner> surface;
};
bool SceneNode::has_intermediate_allocation_state() const noexcept {
    return intermediate_allocation && (intermediate_allocation->width
        || intermediate_allocation->height || intermediate_allocation->surface);
}
std::optional<PixelRect> SceneNode::logical_clip() const noexcept {
    if (requested_source) return requested_source;
    return source ? source : intermediate.local_extent;
}
std::optional<FloatRect> SceneNode::logical_clip_rectangle() const noexcept {
    if (requested_source_rectangle) return requested_source_rectangle;
    if (source_rectangle) return source_rectangle;
    if (intermediate.local_rectangle) return intermediate.local_rectangle;
    const auto r=logical_clip();
    return r ? std::optional<FloatRect>({double(r->x),double(r->y),double(r->width),double(r->height)}) : std::nullopt;
}
FloatRect SceneNode::logical_bounds() const noexcept {
    auto result = bounds;
    if (kind == SceneNodeKind::image || kind == SceneNodeKind::emote_pending) {
        if (kind == SceneNodeKind::image) {
            if (!image && !source_owner) return {result.x,result.y,0,0};
            result.width = source_owner ? source_owner->width() : image->width;
            result.height = source_owner ? source_owner->height() : image->height;
        }
        if (const auto clip = logical_clip_rectangle()) {
            if (clip->width) result.width = clip->width;
            if (clip->height) result.height = clip->height;
        }
    }
    return result;
}
float SceneNode::logical_right(float held_left) const noexcept {
    if (kind == SceneNodeKind::group || (kind == SceneNodeKind::image && !image&&!source_owner)) return 0;
    const float width=static_cast<float>(logical_bounds().width);
    return static_cast<float>(held_left+width)-1.0f;
}
float SceneNode::logical_bottom(float held_top) const noexcept {
    if (kind == SceneNodeKind::group || (kind == SceneNodeKind::image && !image&&!source_owner)) return 0;
    const float height=static_cast<float>(logical_bounds().height);
    return static_cast<float>(held_top+height)-1.0f;
}
namespace {
std::uint64_t new_descriptor_serial() noexcept {
    static std::atomic<std::uint64_t> next{1};
    auto value = next.load(std::memory_order_relaxed);
    while (value != std::numeric_limits<std::uint64_t>::max()) {
        if (next.compare_exchange_weak(value,value+1,std::memory_order_relaxed)) return value;
    }
    return 0;
}
// A scene fork retains each unchanged list of child IDs. Topology edits
// detach the one list they modify; sibling order stays owned by each graph.
class SceneChildIds {
public:
    SceneChildIds()=default;
    const std::vector<SceneNodeId>& read() const noexcept {
        static const std::vector<SceneNodeId> empty_ids;
        return ids_?*ids_:empty_ids;
    }
    std::vector<SceneNodeId>& edit() {
        if (!ids_) ids_=std::make_shared<std::vector<SceneNodeId>>();
        else if (!ids_.unique()) ids_=std::make_shared<std::vector<SceneNodeId>>(*ids_);
        return *ids_;
    }
    auto begin() const noexcept { return read().begin(); }
    auto end() const noexcept { return read().end(); }
    bool empty() const noexcept { return read().empty(); }
    std::size_t capacity() const noexcept { return read().capacity(); }
    std::size_t storage_overhead() const noexcept { return ids_?sizeof(*ids_)+2*sizeof(void*):0; }
private:
    std::shared_ptr<std::vector<SceneNodeId>> ids_;
};
// Copies share the descriptor. Relationships and validation memos stay local to each graph.
struct Entry {
private:
    std::shared_ptr<SceneNode> value_;
    // Owned descriptor values can survive many pending-bank copies. A serial
    // identifies just the inputs of same_scene_refreshed_node_state.
    mutable std::uint64_t descriptor_serial_ = 0;
    mutable std::uint64_t matching_current_ = 0;
    std::uint64_t descriptor_serial() const noexcept {
        if (!descriptor_serial_) descriptor_serial_ = new_descriptor_serial();
        return descriptor_serial_;
    }
    SceneNode& writable_node() {
        if (!value_.unique()) value_ = std::make_shared<SceneNode>(*value_);
        return *value_;
    }
public:
    Entry(SceneNode node, SceneNodeId parent_id, std::uint64_t serial, SceneChildIds child_ids)
        : value_(std::make_shared<SceneNode>(std::move(node))), parent(parent_id),
          sequence(serial), children(std::move(child_ids)) {}
    const SceneNode& node() const noexcept { return *value_; }
    std::shared_ptr<SceneIntermediateAllocationState>* exclusive_output_slot() const noexcept {
        return value_.unique() ? &value_->intermediate_allocation : nullptr;
    }
    bool owns_exclusive_output() const noexcept {
        const auto slot = exclusive_output_slot();
        return slot && slot->use_count() == 1;
    }
    bool exclusive_cold_copy(long descriptor_owners = 2) const noexcept {
        const auto& v=*value_;
        return value_.use_count()==descriptor_owners && v.intermediate_allocation.use_count()==1
            && !v.intermediate.enabled && !v.has_intermediate_allocation_state()
            && v.intermediate.raw_format==v.intermediate_allocation->raw_format;
    }
    SceneNode& edit_node() {
        descriptor_serial_ = matching_current_ = 0;
        return writable_node();
    }
    void replace_node(SceneNode node) {
        value_ = std::make_shared<SceneNode>(std::move(node));
        descriptor_serial_ = matching_current_ = 0;
    }
    void swap_node(Entry& other) noexcept {
        value_.swap(other.value_);
        std::swap(descriptor_serial_,other.descriptor_serial_);
        std::swap(matching_current_,other.matching_current_);
    }
    void set_group_allocation(std::shared_ptr<SceneIntermediateAllocationState> owner) {
        // Isolation replaces the target, which refresh intentionally preserves.
        // A change in availability can affect the normalization precondition.
        if (bool(owner) != bool(node().intermediate_allocation)) matching_current_ = 0;
        writable_node().intermediate_allocation = std::move(owner);
    }
    bool matches_current(const Entry& current) const {
        const auto serial = current.descriptor_serial();
        if (serial && matching_current_ == serial) return true;
        const bool same = detail::same_scene_refreshed_node_state(current.node(),node());
        matching_current_ = same ? serial : 0;
        return same;
    }
    SceneNodeId parent = scene_root;
    std::uint64_t sequence = 0;
    SceneChildIds children;
    // These receipts cover only owned scalar validation and pure affine
    // arithmetic. They grant no resource, topology, draw or budget admission.
    struct Memo {
        std::uint64_t projection_serial = 0, projected_parent = 0;
        bool qualified_envelope=false;
        std::size_t envelope_depth_budget=0;
        bool node_valid=false, affine_valid=false;
        unsigned image_width=0,image_height=0;
        Affine2D incoming,world;
        bool quad_valid=false;
        Color quad_tint;
        std::optional<PixelRect> quad_clip;
    };
    const Memo& memo() const noexcept {
        static const Memo empty;
        return memo_ ? *memo_ : empty;
    }
    Memo& edit_memo() const {
        if (!memo_) memo_ = std::make_shared<Memo>();
        else if (!memo_.unique()) memo_ = std::make_shared<Memo>(*memo_);
        return *memo_;
    }
    void clear_memo() noexcept { memo_.reset(); }
    void take_memo(Entry& source) noexcept { memo_ = std::move(source.memo_); }
    void publish_memo(std::shared_ptr<Memo> value) const noexcept { memo_ = std::move(value); }
private:
    // A Scene fork shares admitted scalar values. Requalification detaches
    // the affected entry before publishing any different inherited values.
    mutable std::shared_ptr<Memo> memo_;
};
// A live Surface owns fixed dimensions and format. Pixel versions and
// backing capacity are observed in intermediate_budget; only externally
// mutable geometry, samplers and live targets need a projection visit.
bool needs_live_projection(const SceneNode& node) noexcept {
    return node.image || node.ordinary_mask || node.shader || node.intermediate.enabled
        || (node.logical_envelope && !detail::envelope_is_immutable(node.logical_envelope));
}
bool has_independent_image(const SceneNode& node) noexcept {
    return node.image && !node.ordinary_mask && !node.shader;
}
enum class RetainedImageProjection { validate, admitted };
// Indices do not retain resources. A topology or classification change drops
// the order. Shared copies keep their own scalar admission and per-entry memos.
struct ValidationOrder {
    static constexpr std::size_t no_parent = std::numeric_limits<std::size_t>::max();
    static constexpr std::size_t min_nodes_for_partial_projection = 32;
    struct Visit {
        std::size_t index, parent, depth;
        std::size_t next_live = 0, next_live_without_images = 0;
    };
    std::vector<Visit> visits;
    std::size_t depth_limit = 0, envelope_objects = 0, envelope_bytes = 0;
    bool accepts(const SceneLimits& limits) const noexcept {
        return depth_limit == limits.max_depth && envelope_objects == limits.max_envelope_objects
            && envelope_bytes == limits.max_envelope_bytes;
    }
    template<class Check>
    void visit_affected(std::size_t changed, RetainedImageProjection images, const Check& check) const {
        auto first = visits.size();
        auto last = first;
        if (changed != no_parent) {
            const auto found = std::find_if(visits.begin(), visits.end(),
                [changed](const Visit& visit) { return visit.index == changed; });
            if (found == visits.end()) throw std::logic_error("Scene edit is absent from its admitted traversal");
            first = std::size_t(found - visits.begin());
            last = first + 1;
            while (last < visits.size() && visits[last].depth > found->depth) ++last;
        }
        // Compose both ascending ranges without moving a live check across
        // the edited subtree or visiting an overlapping node twice.
        for (std::size_t i = 0; i < visits.size();) {
            auto next = images == RetainedImageProjection::admitted
                ? visits[i].next_live_without_images : visits[i].next_live;
            if (i < first) next = std::min(next, first);
            else if (i < last) next = i;
            if (next == visits.size()) break;
            check(visits[next]);
            i = next + 1;
        }
    }
};
bool same_sibling_order(const SceneNode& before, const SceneNode& after) noexcept {
    return before.properties.z == after.properties.z
        && before.properties.sibling_kind == after.properties.sibling_kind
        && before.properties.sibling_name == after.properties.sibling_name;
}
// The graph owns dense entries in ascending ID order. A separate compact
// ID index keeps lookups from scanning the much larger SceneNode values.
// Mutations operate on an owning candidate; no Entry reference escapes an edit.
class SceneEntries {
public:
    using value_type = std::pair<SceneNodeId, Entry>;
    using iterator = std::vector<value_type>::const_iterator;
    using const_iterator = std::vector<value_type>::const_iterator;
    mutable std::shared_ptr<const ValidationOrder> validation_order;
    mutable bool projection_admitted=false;

    SceneEntries() = default;
    SceneEntries(const SceneEntries& other) : id_offsets_(other.id_offsets_) {
        if (other.empty()) return;
        // Most graph candidates add at most one node. Retained spare storage
        // is charged by declared_graph_storage_bytes, including the ID index.
        values_.reserve(other.size() + 1);
        keys_.reserve(other.size() + 1);
        values_.assign(other.begin(), other.end());
        keys_.assign(other.keys_.begin(), other.keys_.end());
        validation_order = other.validation_order;
        projection_admitted = other.projection_admitted;
    }
    SceneEntries& operator=(const SceneEntries& other) {
        if (this != &other) { SceneEntries candidate(other); swap(candidate); }
        return *this;
    }
    SceneEntries(SceneEntries&&) noexcept = default;
    SceneEntries& operator=(SceneEntries&&) noexcept = default;
    const_iterator begin() const noexcept { return values_.begin(); }
    const_iterator end() const noexcept { return values_.end(); }
    std::size_t size() const noexcept { return values_.size(); }
    std::size_t value_capacity() const noexcept { return values_.capacity(); }
    std::size_t key_capacity() const noexcept { return keys_.capacity(); }
    std::size_t changed_index() const noexcept { return ValidationOrder::no_parent; }
    bool empty() const noexcept { return values_.empty(); }
    const value_type& indexed(std::size_t index) const noexcept { return values_[index]; }
    std::size_t index_of(SceneNodeId id) const {
        const auto found=find(id);
        if (found==end()) throw std::invalid_argument("unknown scene node ID");
        return std::size_t(found-begin());
    }
    const_iterator find(SceneNodeId id) const noexcept {
        if (keys_.empty() || id < keys_.front() || id > keys_.back()) return end();
        // Neighbouring IDs in one creation group usually have the same gap
        // between ID and dense index. A hint carries no identity authority.
        const auto predicted = id - id_offsets_[offset_slot(id)];
        if (predicted < keys_.size()) {
            const auto index = static_cast<std::size_t>(predicted);
            if (keys_[index] == id) return begin() + index;
            if (keys_[index] > id && (index == 0 || keys_[index-1] < id)) return end();
        }
        const auto key = std::lower_bound(keys_.begin(), keys_.end(), id);
        return key == keys_.end() || *key != id ? end() : begin() + (key - keys_.begin());
    }
    std::size_t count(SceneNodeId id) const noexcept { return find(id) != end(); }
    Entry& edit(SceneNodeId id) {
        auto& entry = writable_entry(id);
        validation_order.reset();
        projection_admitted = false;
        entry.clear_memo();
        return entry;
    }
    std::vector<SceneNodeId>& edit_children(SceneNodeId id) {
        validation_order.reset();
        projection_admitted = false;
        return writable_entry(id).children.edit();
    }
    void replace_node(SceneNodeId id, SceneNode node) {
        auto& entry = writable_entry(id);
        projection_admitted=false;
        if (!same_sibling_order(entry.node(),node) || needs_live_projection(entry.node())!=needs_live_projection(node)
            || has_independent_image(entry.node()) != has_independent_image(node))
            validation_order.reset();
        entry.replace_node(std::move(node));
        entry.clear_memo();
    }
    // Group allocation cells do not participate in the owned scalar/affine
    // receipts. The graph still validates the live output and its budget.
    void set_group_allocation(SceneNodeId id, std::shared_ptr<SceneIntermediateAllocationState> owner) {
        writable_entry(id).set_group_allocation(std::move(owner));
    }
    const Entry& at(SceneNodeId id) const {
        const auto found = find(id);
        if (found == end()) throw std::out_of_range("map::at");
        return found->second;
    }
    std::pair<iterator, bool> emplace(SceneNodeId id, Entry value) {
        const auto key = std::lower_bound(keys_.begin(), keys_.end(), id);
        const auto index = std::size_t(key - keys_.begin());
        if (key != keys_.end() && *key == id) return {begin() + index, false};
        const auto needed = size() + 1;
        if (needed > values_.capacity() || needed > keys_.capacity()) {
            const auto capacity = std::max(needed, size() <= values_.max_size() / 2 ? size() * 2 : needed);
            values_.reserve(capacity);
            keys_.reserve(capacity);
        }
        // After both reserves, aligned insertion cannot allocate or throw.
        static_assert(std::is_nothrow_move_constructible_v<value_type>);
        static_assert(std::is_nothrow_move_assignable_v<value_type>);
        keys_.insert(keys_.begin() + index, id);
        record_offsets_from(index);
        validation_order.reset();
        projection_admitted = false;
        return {values_.emplace(values_.begin() + index, id, std::move(value)), true};
    }
    std::size_t erase(SceneNodeId id) {
        const auto found = find(id);
        if (found == end()) return 0;
        const auto index = found - begin();
        validation_order.reset();
        projection_admitted = false;
        values_.erase(found);
        keys_.erase(keys_.begin() + index);
        record_offsets_from(index);
        if (empty()) clear();
        return 1;
    }
    void clear() noexcept {
        validation_order.reset();
        projection_admitted = false;
        std::vector<value_type>().swap(values_);
        std::vector<SceneNodeId>().swap(keys_);
    }
    struct PreparedStorage {
        std::vector<value_type> values;
        std::vector<SceneNodeId> keys;
    };
    PreparedStorage prepare_storage(std::size_t needed, std::size_t limit) const {
        PreparedStorage result;
        if (needed > value_capacity() || needed > key_capacity()) {
            const auto capacity = std::max(needed, size() + std::min(size()/2, limit-size()));
            result.values.reserve(capacity);
            result.keys.reserve(capacity);
        }
        return result;
    }
    void commit_structure(std::size_t removed, std::vector<value_type>& retained,
            std::vector<value_type>& appended, PreparedStorage& storage) noexcept {
        static_assert(std::is_nothrow_move_assignable_v<value_type>);
        static_assert(std::is_nothrow_move_constructible_v<value_type>);
        for (auto& entry : retained) writable_entry(entry.first) = std::move(entry.second);
        auto changed = size();
        if (removed != ValidationOrder::no_parent) {
            values_.erase(values_.begin() + removed);
            keys_.erase(keys_.begin() + removed);
            changed = removed;
        }
        if (storage.values.capacity()) {
            for (auto& value : values_) storage.values.push_back(std::move(value));
            storage.keys.insert(storage.keys.end(), keys_.begin(), keys_.end());
            values_.swap(storage.values);
            keys_.swap(storage.keys);
        }
        for (auto& value : appended) {
            keys_.push_back(value.first);
            values_.push_back(std::move(value));
        }
        record_offsets_from(changed);
    }
    void swap(SceneEntries& other) noexcept {
        values_.swap(other.values_); keys_.swap(other.keys_);
        id_offsets_.swap(other.id_offsets_);
        validation_order.swap(other.validation_order);
        std::swap(projection_admitted, other.projection_admitted);
    }
private:
    Entry& writable_entry(SceneNodeId id) {
        const auto found = find(id);
        if (found == end()) throw std::out_of_range("map::at");
        return values_[found - begin()].second;
    }
    // Fixed-size, non-owning hints. Reads stay const, and sparse or colliding
    // IDs always retain the ordered lookup. Only the shifted suffix needs work.
    static constexpr std::size_t offset_count = 32;
    static std::size_t offset_slot(SceneNodeId id) noexcept {
        return static_cast<std::size_t>((id >> 3) % offset_count);
    }
    void record_offsets_from(std::size_t first) noexcept {
        for (auto i=first; i<keys_.size(); ++i)
            id_offsets_[offset_slot(keys_[i])] = keys_[i] - i;
    }
    std::array<SceneNodeId, offset_count> id_offsets_{};
    std::vector<value_type> values_;
    std::vector<SceneNodeId> keys_;
};
struct Graph {
    SceneEntries entries;
    std::vector<SceneNodeId> roots;
    std::uint64_t next_sequence = 1;
};

// A placement borrows unaffected descriptors for synchronous validation.
// Only the edited sibling list, newly placed entries and allocation cells
// that require isolation are owned by the transaction.
struct SceneStructure {
    std::size_t removed = ValidationOrder::no_parent;
    std::vector<SceneEntries::value_type> retained;
    std::vector<SceneEntries::value_type> appended;
    std::optional<std::vector<SceneNodeId>> roots;
    SceneEntries::PreparedStorage storage;
    std::shared_ptr<const ValidationOrder> order;
    std::uint64_t next_sequence = 1;
    bool projection_admitted = false;
};

class PlacedEntries {
    const SceneEntries& source_;
    const SceneStructure& edit_;
    std::size_t retained_count() const noexcept {
        return source_.size() - (edit_.removed != ValidationOrder::no_parent);
    }
public:
    using value_type = SceneEntries::value_type;
    mutable std::shared_ptr<const ValidationOrder> validation_order;
    mutable bool projection_admitted = false;

    PlacedEntries(const SceneEntries& source, const SceneStructure& edit) : source_(source), edit_(edit) {}

    class Iterator {
        const PlacedEntries* entries_;
        std::size_t index_;
    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = SceneEntries::value_type;
        using difference_type = std::ptrdiff_t;
        using pointer = const value_type*;
        using reference = const value_type&;
        Iterator(const PlacedEntries& entries, std::size_t index) noexcept : entries_(&entries), index_(index) {}
        const value_type& operator*() const noexcept { return entries_->indexed(index_); }
        const value_type* operator->() const noexcept { return &**this; }
        Iterator& operator++() noexcept { ++index_; return *this; }
        Iterator operator++(int) noexcept { auto old=*this; ++*this; return old; }
        bool operator==(const Iterator& other) const noexcept {
            return entries_ == other.entries_ && index_ == other.index_;
        }
        bool operator!=(const Iterator& other) const noexcept { return !(*this == other); }
    };
    Iterator begin() const noexcept { return {*this, 0}; }
    Iterator end() const noexcept { return {*this, size()}; }
    bool empty() const noexcept { return size() == 0; }
    std::size_t size() const noexcept { return retained_count() + edit_.appended.size(); }
    std::size_t changed_index() const noexcept { return ValidationOrder::no_parent; }
    const value_type& indexed(std::size_t index) const noexcept {
        if (index >= retained_count()) return edit_.appended[index - retained_count()];
        const auto& row = source_.indexed(index + (index >= edit_.removed));
        const auto changed = std::lower_bound(edit_.retained.begin(), edit_.retained.end(), row.first,
            [](const auto& value, SceneNodeId id) { return value.first < id; });
        return changed != edit_.retained.end() && changed->first == row.first ? *changed : row;
    }
    Iterator find(SceneNodeId id) const noexcept { return {*this, find_index(id)}; }
    const Entry& at(SceneNodeId id) const { return indexed(index_of(id)).second; }
    std::size_t index_of(SceneNodeId id) const {
        const auto index = find_index(id);
        if (index == size()) throw std::invalid_argument("unknown scene node ID");
        return index;
    }
private:
    std::size_t find_index(SceneNodeId id) const noexcept {
        const auto old = source_.find(id);
        if (old != source_.end()) {
            const auto index = static_cast<std::size_t>(old - source_.begin());
            return index == edit_.removed ? size() : index - (index > edit_.removed);
        }
        const auto added = std::lower_bound(edit_.appended.begin(), edit_.appended.end(), id,
            [](const auto& value, SceneNodeId name) { return value.first < name; });
        if (added == edit_.appended.end() || added->first != id) return size();
        return retained_count() + static_cast<std::size_t>(added - edit_.appended.begin());
    }
};
struct PlacedGraph {
    PlacedEntries entries;
    const std::vector<SceneNodeId>& roots;
};

// A single-node edit owns only its replacement. Validation reads the remaining
// graph in place; no live node is temporarily changed and no view escapes this
// pure operation. Public delayed SceneEdit tokens still own complete graphs.
class ReplacedNodeEntries {
    const SceneEntries& base_;
    const SceneEntries::value_type& replacement_;
public:
    mutable std::shared_ptr<const ValidationOrder> validation_order;
    mutable bool projection_admitted=false;
    class Iterator {
        const ReplacedNodeEntries* view_ = nullptr;
        SceneEntries::const_iterator base_;
    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = SceneEntries::value_type;
        using difference_type = std::ptrdiff_t;
        using pointer = const value_type*;
        using reference = const value_type&;
        Iterator() = default;
        Iterator(const ReplacedNodeEntries& view, SceneEntries::const_iterator base)
            : view_(&view), base_(base) {}
        reference operator*() const noexcept {
            return base_->first == view_->replacement_.first ? view_->replacement_ : *base_;
        }
        pointer operator->() const noexcept { return &**this; }
        Iterator& operator++() noexcept { ++base_; return *this; }
        Iterator operator++(int) noexcept { auto old=*this; ++*this; return old; }
        bool operator==(const Iterator& other) const noexcept { return view_==other.view_ && base_==other.base_; }
        bool operator!=(const Iterator& other) const noexcept { return !(*this==other); }
    };
    ReplacedNodeEntries(const SceneEntries& base, const SceneEntries::value_type& replacement)
        : base_(base), replacement_(replacement) {
        const auto& old_node=base.at(replacement.first).node();
        if (same_sibling_order(old_node,replacement.second.node())
            && needs_live_projection(old_node)==needs_live_projection(replacement.second.node())
            && has_independent_image(old_node)==has_independent_image(replacement.second.node())) {
            validation_order=base.validation_order;
            projection_admitted=base.projection_admitted;
        }
        // Validation can refresh borrowed descendant memos before a later
        // failure. The source may use them again only after a full check.
        base.projection_admitted=false;
    }
    std::size_t changed_index() const { return base_.index_of(replacement_.first); }
    const SceneEntries::value_type& indexed(std::size_t index) const noexcept {
        const auto& value=base_.indexed(index);
        return value.first==replacement_.first ? replacement_ : value;
    }
    std::size_t index_of(SceneNodeId id) const { return base_.index_of(id); }
    Iterator begin() const noexcept { return {*this,base_.begin()}; }
    Iterator end() const noexcept { return {*this,base_.end()}; }
    Iterator find(SceneNodeId id) const noexcept { return {*this,base_.find(id)}; }
    const Entry& at(SceneNodeId id) const {
        const auto found=find(id);
        if (found==end()) throw std::out_of_range("map::at");
        return found->second;
    }
    std::size_t count(SceneNodeId id) const noexcept { return base_.count(id); }
    std::size_t size() const noexcept { return base_.size(); }
    bool empty() const noexcept { return base_.empty(); }
};
struct ReplacedNodeGraph {
    ReplacedNodeEntries entries;
    const std::vector<SceneNodeId>& roots;
    ReplacedNodeGraph(const Graph& base, const SceneEntries::value_type& replacement)
        : entries(base.entries,replacement), roots(base.roots) {}
};

template<class GraphView>
bool active_graph_transform(const GraphView& graph,SceneNodeId id) {
    for (;id!=scene_root;id=graph.entries.at(id).parent)
        if (!graph.entries.at(id).node().properties.transform_active) return false;
    return true;
}
using AttachmentViews = std::map<const SceneAttachment*,const Graph*>;
template<class GraphView>
const Entry& require(const GraphView& graph, SceneNodeId id) {
    const auto found = graph.entries.find(id);
    if (found == graph.entries.end()) throw std::invalid_argument("unknown scene node ID");
    return found->second;
}
std::vector<SceneNodeId>& siblings(Graph& graph, SceneNodeId parent) {
    return parent == scene_root ? graph.roots : graph.entries.edit_children(parent);
}
// A traversal is a pure call over a retained graph. Already ordered IDs can be
// borrowed for that call; only a reordered sequence needs its own scratch.
// Public children() still returns an independent owning vector.
class ChildOrder {
    const std::vector<SceneNodeId>* borrowed_=nullptr;
    std::vector<SceneNodeId> owned_;
    const std::vector<SceneNodeId>& values() const noexcept { return borrowed_ ? *borrowed_ : owned_; }
public:
    explicit ChildOrder(const std::vector<SceneNodeId>& ids) noexcept : borrowed_(&ids) {}
    explicit ChildOrder(std::vector<SceneNodeId>&& ids) noexcept : owned_(std::move(ids)) {}
    ChildOrder(ChildOrder&&) noexcept = default;
    ChildOrder(const ChildOrder&) = delete;
    auto begin() const noexcept { return values().begin(); }
    auto end() const noexcept { return values().end(); }
    auto rbegin() const noexcept { return values().rbegin(); }
    auto rend() const noexcept { return values().rend(); }
    bool empty() const noexcept { return values().empty(); }
};
bool sibling_precedes(const Entry& left, const Entry& right) {
    const auto& a=left.node().properties;
    const auto& b=right.node().properties;
    const auto order=compare_sibling_keys(a.sibling_kind,a.z,a.sibling_name,
                                         b.sibling_kind,b.z,b.sibling_name);
    if (order) return order<0;
    if (left.node().properties.z!=right.node().properties.z)
        return left.node().properties.z<right.node().properties.z;
    return left.sequence<right.sequence;
}
template<class GraphView>
ChildOrder ordered_child_ids(const GraphView& graph, const std::vector<SceneNodeId>& ids) {
    if (ids.size()<2) return ChildOrder(ids);
    const auto* previous=&graph.entries.at(ids.front());
    bool sorted=true;
    for (std::size_t i=1;i<ids.size();++i) {
        const auto* current=&graph.entries.at(ids[i]);
        if (sibling_precedes(*current,*previous)) { sorted=false;break; }
        previous=current;
    }
    if (sorted) return ChildOrder(ids);
    struct Child { SceneNodeId id; const Entry* entry; };
    std::vector<Child> ordered;ordered.reserve(ids.size());
    for (const auto child:ids) ordered.push_back({child,&graph.entries.at(child)});
    std::sort(ordered.begin(),ordered.end(),[&](const Child& a,const Child& b) { return sibling_precedes(*a.entry,*b.entry); });
    auto result=ids;
    for (std::size_t i=0;i<result.size();++i) result[i]=ordered[i].id;
    return ChildOrder(std::move(result));
}
template<class GraphView>
ChildOrder ordered_children(const GraphView& graph, SceneNodeId id) {
    return ordered_child_ids(graph, id == scene_root ? graph.roots : require(graph, id).children.read());
}
void detach(Graph& graph, SceneNodeId id) {
    auto& ids = siblings(graph, graph.entries.at(id).parent);
    const auto found = std::find(ids.begin(), ids.end(), id);
    if (found == ids.end()) throw std::logic_error("inconsistent scene hierarchy");
    ids.erase(found);
}
void remove_subtrees(Graph& graph, const std::vector<SceneNodeId>& roots) {
    for (const auto id : roots) {
        (void)require(graph, id);
        detach(graph, id);
        std::vector<SceneNodeId> pending{id};
        while (!pending.empty()) {
            const auto current = pending.back();
            pending.pop_back();
            const auto& entry = graph.entries.at(current);
            pending.insert(pending.end(), entry.children.begin(), entry.children.end());
            graph.entries.erase(current);
        }
    }
}
bool leaf_mask_fits(const SceneNode& node, const OrdinaryMaskImage& mask) {
    if (mask.extent_only || node.kind == SceneNodeKind::group || (node.surface_format != 1 && node.surface_format != 2)) return false;
    if (node.kind == SceneNodeKind::image)
        return node.source_owner ? node.source_owner->width()==mask.width && node.source_owner->height()==mask.height
            : node.image && node.image->width == mask.width && node.image->height == mask.height;
    return node.kind == SceneNodeKind::solid && node.bounds.width == mask.width && node.bounds.height == mask.height;
}
void validate_node(const SceneNode& node) {
    if (node.surface_layer_use && (!node.image || node.surface_layer_use->image() != node.image.get()))
        throw std::invalid_argument("ordinary file layer source use differs from its image");
    if (node.matrix_cache) validate_layer_matrix_cache(node.matrix_cache->read());
    const bool cold = node.kind == SceneNodeKind::emote_pending;
    if (cold && (!(node.bounds.width > 0 && node.bounds.width <= 8192)
            || !(node.bounds.height > 0 && node.bounds.height <= 8192)
            || node.bounds.width != std::floor(node.bounds.width) || node.bounds.height != std::floor(node.bounds.height)))
        throw std::invalid_argument("invalid cold E-mote canvas");
    const auto image_width=cold ? static_cast<unsigned>(node.bounds.width)
        : node.source_owner?node.source_owner->width():node.image?node.image->width:0;
    const auto image_height=cold ? static_cast<unsigned>(node.bounds.height)
        : node.source_owner?node.source_owner->height():node.image?node.image->height:0;
    if (node.source_owner && (node.kind!=SceneNodeKind::image || node.image
        || node.source_owner->format()==SurfaceSourceFormat::gray8
        || node.surface_format!=unsigned(node.source_owner->format())))
        throw std::invalid_argument("live scene source requires its actual RGBX/RGBA identity and format");
    if (node.source_owner || cold) {
        if (!image_width||!image_height) throw std::invalid_argument("live scene source has no actual dimensions");
        const auto check=[&](FloatRect crop) {
            for (const auto value:{crop.x,crop.y,crop.width,crop.height})
                if (!std::isfinite(value)||std::abs(value)>1000000)
                    throw std::invalid_argument("live scene crop exceeds the finite coordinate domain");
            if (crop.x<0||crop.y<0||crop.width<0||crop.height<0
                ||crop.x+crop.width>image_width||crop.y+crop.height>image_height)
                throw std::invalid_argument("live scene crop exceeds the actual source dimensions");
        };
        if (node.source) { const auto r=*node.source; check({double(r.x),double(r.y),double(r.width),double(r.height)}); }
        if (node.source_rectangle) check(*node.source_rectangle);
    }
    const auto& order = node.properties.sibling_name;
    if (!valid_sibling_key(node.properties.sibling_kind, node.properties.z, order))
        throw std::invalid_argument("scene sibling kind and key differ");
    if (order.size() > 767 || (!order.empty() && !sibling_identifier(order)))
        throw std::invalid_argument("scene sibling name exceeds the ASCII identifier subset");
    validate_sampling(node.sampling);
    validate_layer_render_style(node.style);
    validate_affine(node.properties.transform);
    validate_color(node.properties.tint);
    if (!std::isfinite(node.properties.opacity) || std::abs(node.properties.opacity) > 1000000)
        throw std::invalid_argument("scene held opacity must be finite within one million");
    if (node.properties.clip && (node.properties.clip->width < 0 || node.properties.clip->height < 0))
        throw std::invalid_argument("negative scene clip extent");
    if (node.requested_source) {
        const auto requested = *node.requested_source;
        if ((!cold && (node.kind != SceneNodeKind::image || (!node.image&&!node.source_owner))) || !node.source
            || requested.x < -1000000 || requested.x > 1000000
            || requested.y < -1000000 || requested.y > 1000000
            || requested.width <= 0 || requested.width > 1000000
            || requested.height <= 0 || requested.height > 1000000
            || image_width > unsigned(std::numeric_limits<int>::max())
            || image_height > unsigned(std::numeric_limits<int>::max()))
            throw std::invalid_argument("scene requested crop requires a bounded positive image rectangle");
        auto actual = intersect_pixels(requested, {0,0,int(image_width),int(image_height)});
        if (!actual.width || !actual.height) actual = {0,0,0,0};
        if (node.source->x != actual.x || node.source->y != actual.y
            || node.source->width != actual.width || node.source->height != actual.height)
            throw std::invalid_argument("scene actual crop differs from its safe requested intersection");
    }
    if (node.requested_source_rectangle) {
        const auto r=*node.requested_source_rectangle;
        if ((!cold && (node.kind != SceneNodeKind::image || (!node.image&&!node.source_owner))) || !node.source_rectangle || node.requested_source)
            throw std::invalid_argument("float requested crop requires an image and independent safe rectangle");
        for (const auto value : {r.x,r.y,r.width,r.height})
            if (!std::isfinite(value) || std::abs(value)>1000000)
                throw std::invalid_argument("float requested crop exceeds the finite coordinate budget");
        if (r.width <= 0 || r.height <= 0) throw std::invalid_argument("float image clip requires positive extents");
        auto expected=intersect_rectangles(r,{0,0,double(image_width),double(image_height)});
        if (!expected.width || !expected.height) expected={0,0,0,0};
        const auto actual=*node.source_rectangle;
        if (actual.x!=expected.x || actual.y!=expected.y || actual.width!=expected.width || actual.height!=expected.height)
            throw std::invalid_argument("float crop differs from its safe requested intersection");
    }
    const auto& intermediate = node.intermediate;
    if (node.kind != SceneNodeKind::group && (node.logical_envelope || node.intermediate_allocation))
        throw std::invalid_argument("logical content/render allocation requires a group receiver");
    if (intermediate.raw_format != 1 && intermediate.raw_format != 2)
        throw std::invalid_argument("unknown intermediate raw format");
    if (node.surface_format > 2) throw std::invalid_argument("unknown ordinary surface format");
    if (node.ordinary_mask && !leaf_mask_fits(node,*node.ordinary_mask))
        throw std::invalid_argument("ordinary mask requires matching logical foreground dimensions and format 1 or 2");
    if (node.kind != SceneNodeKind::group && (intermediate.enabled
        || intermediate.raw_format != 2 || intermediate.local_extent || intermediate.local_rectangle || intermediate.mask))
        throw std::invalid_argument("intermediate state requires a scene group");
    if (intermediate.local_extent && (intermediate.local_extent->width < 0
        || intermediate.local_extent->height < 0))
        throw std::invalid_argument("intermediate local extent must be nonnegative");
    if (intermediate.local_rectangle) {
        const auto r=*intermediate.local_rectangle;
        for (const auto value : {r.x,r.y,r.width,r.height})
            if (!std::isfinite(value) || std::abs(value)>1000000)
                throw std::invalid_argument("float local extent exceeds finite coordinate budget");
        if (r.width<0 || r.height<0) throw std::invalid_argument("float local extent must be nonnegative");
    }
    switch (node.kind) {
    case SceneNodeKind::emote_pending:
        if (node.image || node.source_owner)
            throw std::invalid_argument("cold E-mote descriptor requires positive geometry without pixels");
        break;
    case SceneNodeKind::group:
        if (node.ordinary_mask || node.image || node.source || node.source_rectangle || node.bounds.x != 0 || node.bounds.y != 0
            || node.bounds.width != 0 || node.bounds.height != 0)
            throw std::invalid_argument("scene group cannot own drawable geometry");
        break;
    case SceneNodeKind::solid:
        if (node.image || node.source || node.source_rectangle) throw std::invalid_argument("scene solid cannot own an image or crop");
        break;
    case SceneNodeKind::image:
        if (!node.image&&!node.source_owner) throw std::invalid_argument("scene image requires an actual source owner");
        break;
    default:
        throw std::invalid_argument("unknown scene node kind");
    }
}
// A public image can have a mutable alias. Its actual dimensions are
// compared before reuse; pixels/alpha/capacity still go through the original
// DrawList and intermediate validators on every command, including hidden
// nodes. A managed Surface's scalar shape has the lifetime of its owner.
// A mutable mask can still change the drawable's admission.
void validate_owned_entry(const Entry& entry) {
    const auto& node=entry.node();
    const auto& previous=entry.memo();
    // validate_node only consumes scalar fields and foreground dimensions
    // here. Shader bindings, logical envelopes and intermediate masks have
    // their own live validation in the projection and resource passes.
    const bool eligible = !node.ordinary_mask;
    const unsigned width = node.source_owner ? node.source_owner->width() : node.image ? node.image->width : 0;
    const unsigned height = node.source_owner ? node.source_owner->height() : node.image ? node.image->height : 0;
    if (eligible && previous.node_valid && previous.image_width==width && previous.image_height==height) {
        // LayerMatrixCache is final and validates before every publication.
        // No external mutable reference to its stored matrices is exposed.
        return;
    }
    if (previous.node_valid) entry.edit_memo().node_valid=false;
    validate_node(node);
    if (eligible) {
        auto& memo=entry.edit_memo();
        memo.image_width=width;memo.image_height=height;memo.node_valid=true;
    }
}
bool identical_affine(const Affine2D& a,const Affine2D& b) noexcept {
    const auto same=[](double x,double y) {
        std::uint64_t xb=0,yb=0;
        static_assert(sizeof(xb)==sizeof(x));
        std::memcpy(&xb,&x,sizeof(x));std::memcpy(&yb,&y,sizeof(y));
        return xb==yb;
    };
    return same(a.a,b.a) && same(a.b,b.b) && same(a.c,b.c)
        && same(a.d,b.d) && same(a.tx,b.tx) && same(a.ty,b.ty);
}
Affine2D validated_entry_affine(const Entry& entry,Entry::Memo& memo,const Affine2D& incoming) {
    if (memo.affine_valid && identical_affine(memo.incoming,incoming)) return memo.world;
    memo.quad_valid=false;
    const auto world=compose_affine(incoming,entry.node().properties.transform);
    memo.incoming=incoming;memo.world=world;memo.affine_valid=true;
    return world;
}
void capture_source(DrawQuad& quad,const SceneNode& node) {
    quad.ordinary_cache=node.ordinary_cache;
    if (!node.source_owner) { quad.image=node.image; return; }
    const auto sample=node.source_owner->sample();
    if (!sample.rgba) throw std::logic_error("gray live source has no supported RGBA Scene sampler");
    quad.image=sample.rgba; quad.source_owner=sample.owner;
    quad.captured_source_revision=sample.revision; quad.surface_format=unsigned(sample.format);
}
Color modulate(Color parent, const SceneProperties& local) {
    return {parent.r * local.tint.r, parent.g * local.tint.g, parent.b * local.tint.b,
            parent.a * local.tint.a * std::clamp(local.opacity,0.0,1.0)};
}
bool has_render_style(const LayerRenderStyle& style) noexcept {
    return style.mode != LayerBlendMode::normal || style.color_key
        || style.mask_vague != -1 || style.mask_step || style.negative || style.grayscale;
}
void apply_content_style(DrawQuad& quad, const SceneNode& owner) {
    if (!has_render_style(owner.style)) return;
    if (has_render_style(quad.style))
        throw std::logic_error("nested ordinary content render styles are unsupported");
    quad.style = owner.style;
}
struct Visit {
    SceneNodeId id;
    Affine2D transform;
    Color tint;
    std::optional<PixelRect> clip;
    bool visible;
    std::size_t depth;
};
using IntermediateExtent = SceneIntermediateExtent;
// Rounded binary32 steps keep the native ordinary envelope's zero seed and
// inclusive pixel-corner semantics explicit. Native fused-operation/driver
// bit equivalence is a separate scope from this finite software contract.
float envelope_float(double value) {
    if (!std::isfinite(value) || std::abs(value) > std::numeric_limits<float>::max())
        throw std::invalid_argument("intermediate envelope exceeds finite float32 range");
    volatile float rounded = static_cast<float>(value);
    return rounded;
}
float envelope_add(float left, float right) { return envelope_float(double(left) + right); }
float envelope_multiply(float left, float right) { return envelope_float(double(left) * right); }
struct EnvelopeMatrix {
    float a = 1, b = 0, c = 0, d = 1, tx = 0, ty = 0;
};
EnvelopeMatrix envelope_compose(EnvelopeMatrix parent, Affine2D transform) {
    const EnvelopeMatrix local{envelope_float(transform.a),envelope_float(transform.b),
        envelope_float(transform.c),envelope_float(transform.d),
        envelope_float(transform.tx),envelope_float(transform.ty)};
    const auto sum_products = [](float a,float b,float c,float d) {
        return envelope_add(envelope_multiply(a,b),envelope_multiply(c,d));
    };
    return {sum_products(parent.a,local.a,parent.c,local.b),
            sum_products(parent.b,local.a,parent.d,local.b),
            sum_products(parent.a,local.c,parent.c,local.d),
            sum_products(parent.b,local.c,parent.d,local.d),
            envelope_add(sum_products(parent.a,local.tx,parent.c,local.ty),parent.tx),
            envelope_add(sum_products(parent.b,local.tx,parent.d,local.ty),parent.ty)};
}
struct OrdinaryEnvelope {
    float left = 0, top = 0, right = 0, bottom = 0, width = 0, height = 0;
    void include(float x, float y) {
        const bool horizontal = x < left || x > right;
        const bool vertical = y < top || y > bottom;
        left = std::min(left,x); right = std::max(right,x);
        top = std::min(top,y); bottom = std::max(bottom,y);
        if (horizontal) width = envelope_add(envelope_add(right,-left),1);
        if (vertical) height = envelope_add(envelope_add(bottom,-top),1);
    }
};
unsigned envelope_dimension(float value) {
    if (value < 0) throw std::invalid_argument("negative intermediate envelope dimension");
    const auto rounded = std::ceil(double(value));
    if (rounded > std::numeric_limits<int>::max())
        throw std::length_error("intermediate envelope dimension exceeds int range");
    return static_cast<unsigned>(rounded);
}
void validate_envelope(const SceneLogicalEnvelope& source,const SceneLimits& limits,std::size_t parent_depth=0) {
    switch (source.kind) {
    case SceneLogicalEnvelopeKind::text_current_page:
    case SceneLogicalEnvelopeKind::anime_key0:
    case SceneLogicalEnvelopeKind::video_selected_ilayer:
    case SceneLogicalEnvelopeKind::ui_content: break;
    default: throw std::invalid_argument("unknown logical envelope producer kind");
    }
    if (source.objects.size() > limits.max_envelope_objects
        || source.objects.capacity() > limits.max_envelope_bytes/sizeof(SceneLogicalEnvelopeObject))
        throw std::length_error("logical envelope object/metadata budget exceeded");
    std::array<std::size_t, 64> inline_depths;
    std::vector<std::size_t> large_depths;
    auto* depths = inline_depths.data();
    if (source.objects.size() > inline_depths.size()) {
        large_depths.resize(source.objects.size());
        depths = large_depths.data();
    }
    for (std::size_t index=0;index<source.objects.size();++index) {
        const auto& object=source.objects[index];
        validate_affine(object.transform);
        for (const auto value : {object.width,object.height})
            if (!std::isfinite(value) || std::abs(value) > std::numeric_limits<float>::max())
                throw std::invalid_argument("logical envelope dimensions exceed the finite bounded getter domain");
        if (object.parent != UINT32_MAX && object.parent >= index)
            throw std::invalid_argument("logical envelope parent must precede its child");
        const auto depth=object.parent == UINT32_MAX ? parent_depth+1 : depths[object.parent]+1;
        if (depth > limits.max_depth) throw std::length_error("logical envelope depth budget exceeded");
        depths[index] = depth;
    }
}
void include_envelope_rectangle(OrdinaryEnvelope& envelope,EnvelopeMatrix transform,
                                float width,float height,float x=0,float y=0) {
    if (!width || !height) return; // E-26 actual zero rectangle; children still run.
    for (const auto px : {x,envelope_add(x,envelope_add(width,-1))})
        for (const auto py : {y,envelope_add(y,envelope_add(height,-1))}) {
            const auto point_x=envelope_add(envelope_add(envelope_multiply(transform.a,px),envelope_multiply(transform.c,py)),transform.tx);
            const auto point_y=envelope_add(envelope_add(envelope_multiply(transform.b,px),envelope_multiply(transform.d,py)),transform.ty);
            envelope.include(point_x,point_y);
        }
}
void include_logical_envelope(OrdinaryEnvelope& envelope,const SceneLogicalEnvelope& source,
                              EnvelopeMatrix parent,const SceneLimits& limits,std::size_t parent_depth) {
    validate_envelope(source,limits);
    std::vector<EnvelopeMatrix> transforms;
    std::vector<std::size_t> depths;
    transforms.reserve(source.objects.size()); depths.reserve(source.objects.size());
    for (const auto& object : source.objects) {
        const auto depth=object.parent == UINT32_MAX ? parent_depth+1 : depths[object.parent]+1;
        if (depth > limits.max_depth) throw std::length_error("combined logical/scene envelope depth exceeded");
        const auto inherited=object.parent == UINT32_MAX ? parent : transforms[object.parent];
        const auto transform=envelope_compose(inherited,object.transform);
        transforms.push_back(transform); depths.push_back(depth);
        if (object.contributes_rectangle)
            include_envelope_rectangle(envelope,transform,envelope_float(object.width),envelope_float(object.height));
    }
}
template<class GraphView>
IntermediateExtent intermediate_extent(const GraphView& graph, SceneNodeId id,
                                      const SceneLimits& limits, const SceneContent* content = nullptr) {
    const auto& node = require(graph,id).node();
    if (node.intermediate.mask)
        return {0,0,node.intermediate.mask->width,node.intermediate.mask->height,false};
    const auto& float_extent=node.intermediate.local_rectangle;
    if (float_extent && float_extent->width>0 && float_extent->height>0)
        return {float_extent->x,float_extent->y,envelope_dimension(static_cast<float>(float_extent->width)),
            envelope_dimension(static_cast<float>(float_extent->height)),false};
    const auto& explicit_extent = node.intermediate.local_extent;
    if (explicit_extent && explicit_extent->width > 0 && explicit_extent->height > 0)
        return {double(explicit_extent->x),double(explicit_extent->y),
                unsigned(explicit_extent->width),unsigned(explicit_extent->height),false};
    struct EnvelopeVisit { SceneNodeId id; EnvelopeMatrix transform; std::size_t depth; };
    std::vector<EnvelopeVisit> pending{{id,{},0}};
    OrdinaryEnvelope envelope;
    std::size_t visits = 0;
    while (!pending.empty()) {
        auto visit = pending.back(); pending.pop_back();
        if (++visits > graph.entries.size()) throw std::logic_error("cycle in intermediate envelope");
        if (visit.depth > limits.max_depth) throw std::length_error("intermediate envelope depth exceeded");
        const auto& entry = require(graph,visit.id);
        const auto& current = entry.node();
        if (content && content->count(visit.id) && !current.logical_envelope)
            throw std::logic_error("automatic intermediate SceneContent envelope is unsupported");
        // A composed child group collects its ordinary subtree geometry.
        // Its shader runs on its own output, after that collection.
        if (current.shader && !(current.kind == SceneNodeKind::group && current.intermediate.enabled))
            throw std::logic_error("automatic intermediate shader envelope is unsupported");
        // The target group's transform belongs to its final composite. Every
        // descendant applies its own transform, even when hidden or alpha zero.
        if (visit.id != id) visit.transform = envelope_compose(visit.transform,current.properties.transform);
        if (current.logical_envelope)
            include_logical_envelope(envelope,*current.logical_envelope,visit.transform,limits,visit.depth);
        if (current.kind != SceneNodeKind::group) {
            const auto logical = current.logical_bounds();
            include_envelope_rectangle(envelope,visit.transform,
                                       envelope_float(logical.width),envelope_float(logical.height),
                                       envelope_float(logical.x),envelope_float(logical.y));
        }
        for (const auto child : entry.children)
            pending.push_back({child,visit.transform,visit.depth+1});
    }
    return {envelope.left,envelope.top,envelope_dimension(envelope.width),
            envelope_dimension(envelope.height),true};
}
struct IntermediateAllocation { unsigned width=0,height=0; };
IntermediateAllocation intermediate_allocation(const SceneNode& node,IntermediateExtent request) {
    const auto& known=node.intermediate_allocation;
    if (!node.intermediate.mask && known && known->width && known->height
        && known->raw_format == node.intermediate.raw_format
        && known->width >= request.width && known->height >= request.height)
        return {known->width,known->height};
    if (!request.width || !request.height) return {};
    return {request.width,request.height};
}
// Staging/queries never mutate dimensions. The final frame publishes these
// small scalar owners only after every pass, resource and output validates.
class AllocationCandidate {
    struct Plan {
        std::shared_ptr<SceneIntermediateAllocationState> owner;
        IntermediateAllocation dimensions;
        unsigned raw_format;
        std::uint64_t revision;
    };
    std::map<SceneIntermediateAllocationState*,Plan> plans_;
public:
    void add(const std::shared_ptr<SceneIntermediateAllocationState>& owner,
             IntermediateAllocation dimensions, unsigned format) {
        if (!owner) throw std::logic_error("intermediate group has no allocation identity");
        const bool changed=owner->width!=dimensions.width || owner->height!=dimensions.height
            || owner->raw_format!=format;
        if (changed && owner->revision==std::numeric_limits<std::uint64_t>::max())
            throw std::length_error("intermediate allocation revision exhausted");
        const auto inserted=plans_.emplace(owner.get(),Plan{owner,dimensions,format,owner->revision});
        const auto& prior=inserted.first->second;
        if (!inserted.second && (prior.dimensions.width!=dimensions.width || prior.dimensions.height!=dimensions.height
            || prior.raw_format!=format))
            throw std::logic_error("same allocation owner has conflicting frame requests");
    }
    bool current() const noexcept {
        for (const auto& item : plans_) if (item.second.owner->revision!=item.second.revision) return false;
        return true;
    }
    void publish() noexcept {
        for (const auto& item : plans_) {
            const auto& plan=item.second;
            auto& state=*plan.owner;
            if (state.width==plan.dimensions.width && state.height==plan.dimensions.height && state.raw_format==plan.raw_format) continue;
            state.width=plan.dimensions.width; state.height=plan.dimensions.height; state.raw_format=plan.raw_format;
            ++state.revision;
        }
    }
};
// A successful projection already measured every active intermediate. Counts
// and sizes commute while all limits fit. On any possible refusal, keep the
// original ordered budget walk and its first error.
struct ProjectedTargets {
    std::size_t groups=0,targets=0,bytes=0;
    bool fits=true;
    void observe(IntermediateAllocation extent,const SceneLimits& limits) noexcept {
        if (!fits) return;
        if (groups==limits.max_intermediate_groups) { fits=false; return; }
        ++groups;
        if (!extent.width || !extent.height) return;
        if (extent.width>unsigned(std::numeric_limits<int>::max()) ||
            extent.height>unsigned(std::numeric_limits<int>::max())) { fits=false; return; }
        const auto room=limits.max_intermediate_bytes-bytes;
        if (extent.width>room/extent.height/4) { fits=false; return; }
        ++targets;
        bytes+=std::size_t(extent.width)*extent.height*4;
    }
};
template<class GraphView>
void validate_intermediate_transform(const GraphView& graph, SceneNodeId id,
                                     const SceneNode& node, Affine2D world,
                                     const SceneLimits& limits,ProjectedTargets& targets) {
    if (!node.intermediate.enabled || !active_graph_transform(graph,id)) return;
    const auto extent = intermediate_extent(graph,id,limits);
    const auto allocated=intermediate_allocation(node,extent);
    targets.observe(allocated,limits);
    if (!allocated.width || !allocated.height) return;
    DrawQuad quad;
    quad.transform = world;
    quad.bounds = {extent.automatic ? extent.x : 0, extent.automatic ? extent.y : 0,
                   double(extent.automatic ? allocated.width : extent.width),
                   double(extent.automatic ? allocated.height : extent.height)};
    validate_draw_list({allocated.width, allocated.height, {0,0,0,0}, {quad}}, limits.render);
}

// Owned scalar proofs apply only under the same depth/envelope bounds and
// rounding mode. Actual samplers, mutable bounds, target sizes and resource
// budgets are observed on every admission, including for hidden placements.
template<class GraphView>
void install_validation_order(const GraphView& graph, const SceneLimits& limits,
                              std::shared_ptr<ValidationOrder> order) {
    order->depth_limit = limits.max_depth;
    order->envelope_objects = limits.max_envelope_objects;
    order->envelope_bytes = limits.max_envelope_bytes;
    auto live=order->visits.size();
    auto other_live=live;
    for (std::size_t i=live;i>0;--i) {
        auto& v=order->visits[i-1];
        const auto& node=graph.entries.indexed(v.index).second.node();
        if (needs_live_projection(node)) {
            live=i-1;
            if (!has_independent_image(node)) other_live=i-1;
        }
        v.next_live=live;
        v.next_live_without_images=other_live;
    }
    graph.entries.validation_order=std::move(order);
}
template<class GraphView>
void validate_graph_projection(const GraphView& graph,const SceneLimits& limits,ProjectedTargets& targets,
                               std::size_t appended_root,RetainedImageProjection images) {
    const bool nearest = std::fegetround() == FE_TONEAREST;
    const auto same_color=[](Color a,Color b) {
        static_assert(sizeof(Color)==4*sizeof(double));
        return std::memcmp(&a,&b,sizeof(Color))==0;
    };
    const auto same_clip=[](const std::optional<PixelRect>& a,const std::optional<PixelRect>& b) {
        return bool(a)==bool(b) && (!a || (a->x==b->x && a->y==b->y
            && a->width==b->width && a->height==b->height));
    };
    const bool inherited=graph.entries.projection_admitted || appended_root!=ValidationOrder::no_parent;
    graph.entries.projection_admitted=false;
    bool eligible = nearest && graph.entries.size() >= ValidationOrder::min_nodes_for_partial_projection;
    const auto validate_visit=[&](const ValidationOrder::Visit& visit) {
        if (visit.depth>limits.max_depth) throw std::length_error("scene depth budget exceeded");
        const auto& item=graph.entries.indexed(visit.index);
        const auto& entry=item.second;const auto& node=entry.node();
        const auto* parent=visit.parent==ValidationOrder::no_parent ? nullptr
            : &graph.entries.indexed(visit.parent).second;
        validate_owned_entry(entry);
        if (const auto& envelope=node.logical_envelope) {
            const auto depth_budget=limits.max_depth-visit.depth;
            const auto& previous=entry.memo();
            if (!previous.qualified_envelope || depth_budget<previous.envelope_depth_budget
                || envelope->objects.size()>limits.max_envelope_objects
                || envelope->objects.capacity()>limits.max_envelope_bytes/sizeof(SceneLogicalEnvelopeObject)) {
                validate_envelope(*envelope,limits,visit.depth);
                auto& memo=entry.edit_memo();
                memo.qualified_envelope=detail::envelope_is_immutable(envelope);
                memo.envelope_depth_budget=depth_budget;
            }
        }
        const auto parent_serial = parent ? parent->memo().projection_serial : 0;
        const bool can_reuse = nearest && (!parent || parent_serial);
        const auto& previous=entry.memo();
        if (can_reuse && previous.projection_serial && previous.projected_parent == parent_serial) {
            // Envelopes, render targets and resource budgets stay live even
            // when this branch's inherited geometry is already qualified.
            validate_intermediate_transform(graph,item.first,node,previous.world,limits,targets);
            return;
        }
        // A failed candidate may share the underlying entries with the live
        // graph. Revoke the old qualification before changing any derived value.
        auto& memo=entry.edit_memo();
        memo.projection_serial = 0;
        const auto world=validated_entry_affine(entry,memo,parent ? parent->memo().world : Affine2D{});
        validate_intermediate_transform(graph,item.first,node,world,limits,targets);
        const auto tint=modulate(parent ? parent->memo().quad_tint : Color{},node.properties);
        auto clip=parent ? parent->memo().quad_clip : std::optional<PixelRect>{};
        if (node.properties.clip) clip=clip ? intersect_pixels(*clip,*node.properties.clip) : node.properties.clip;
        if (!memo.quad_valid || !same_color(memo.quad_tint,tint) || !same_clip(memo.quad_clip,clip)) {
            memo.quad_valid=false;memo.quad_tint=tint;memo.quad_clip=clip;
        }
        memo.projected_parent = parent_serial;
        if (can_reuse) memo.projection_serial = new_descriptor_serial();
    };
    // Node/topology errors precede quad/resource errors. Record the latter
    // in original traversal order. Overflow uses the full reader. Entries
    // outside an inherited affected range have already passed both phases
    // and cannot own any mutable texture, shader or mask.
    std::array<std::size_t,128> draw_indices;
    std::size_t draw_count=0;
    const auto check=[&](const ValidationOrder::Visit& visit) {
        validate_visit(visit);
        const auto& entry=graph.entries.indexed(visit.index).second;
        const auto& node=entry.node();
        if ((!entry.memo().quad_valid || node.image || node.shader || node.ordinary_mask)
            && draw_count<=draw_indices.size()) {
            if (draw_count<draw_indices.size()) draw_indices[draw_count]=visit.index;
            ++draw_count;
        }
        if (eligible && (!entry.memo().projection_serial || (!needs_live_projection(entry.node()) &&
                (!entry.memo().node_valid || (entry.node().logical_envelope && !entry.memo().qualified_envelope)))))
            eligible = false;
    };
    if (graph.entries.validation_order) {
        const auto& order=*graph.entries.validation_order;
        if (inherited && eligible && order.accepts(limits)) {
            const auto changed = appended_root==ValidationOrder::no_parent ? graph.entries.changed_index() : appended_root;
            order.visit_affected(changed,images,check);
        } else {
            for (const auto& visit : order.visits) check(visit);
        }
    } else if (!graph.entries.empty()) {
        auto order=std::make_shared<ValidationOrder>();order->visits.reserve(graph.entries.size());
        std::vector<ValidationOrder::Visit> pending;pending.reserve(graph.entries.size());
        const auto roots=ordered_children(graph,scene_root);
        for (auto it=roots.rbegin();it!=roots.rend();++it)
            pending.push_back({graph.entries.index_of(*it),ValidationOrder::no_parent,1});
        while (!pending.empty()) {
            const auto visit=pending.back();pending.pop_back();
            if (order->visits.size()==graph.entries.size()) throw std::logic_error("cycle or duplicate scene child");
            check(visit);
            order->visits.push_back(visit);
            const auto& item=graph.entries.indexed(visit.index);
            const auto& entry=item.second;
            if (entry.children.empty()) continue;
            const auto children=ordered_child_ids(graph,entry.children.read());
            for (auto it=children.rbegin();it!=children.rend();++it) {
                const auto index=graph.entries.index_of(*it);
                if (graph.entries.indexed(index).second.parent!=item.first) throw std::logic_error("inconsistent scene parent");
                if (visit.depth==std::numeric_limits<std::size_t>::max()) throw std::length_error("scene depth overflow");
                pending.push_back({index,visit.index,visit.depth+1});
            }
        }
        if (order->visits.size()!=graph.entries.size()) throw std::logic_error("unreachable scene node");
        install_validation_order(graph, limits, std::move(order));
    }
    auto render_limits=limits.render;render_limits.max_commands=limits.max_nodes;
    const std::optional<PixelRect> no_source;
    const std::optional<FloatRect> no_source_rectangle;
    // Preserve node/topology errors before the first ordered quad/resource
    // error. The reader only borrows data from this completed pure traversal.
    // validate_graph already checked the complete Scene node count. Keep
    // that admission even if only some commands need their resource reader.
    const bool sparse=draw_count<=draw_indices.size() && draw_count<graph.entries.size()
        && graph.entries.size()<=render_limits.max_commands;
    detail::validate_borrowed_draw_list(1,1,{0,0,0,0},sparse?draw_count:graph.entries.size(),render_limits,
        [&](std::size_t index)->detail::BorrowedDrawQuad {
            const auto dense=sparse ? draw_indices[index] : graph.entries.validation_order->visits[index].index;
            const auto& entry=graph.entries.indexed(dense).second;
            const auto& node=entry.node();
            auto* receipt=entry.memo().quad_valid ? nullptr : &entry.edit_memo().quad_valid;
            const auto& memo=entry.memo();
            // SourceOwner and cold canvases validated their crops against their
            // actual dimensions in validate_node. Neither supplies an image here.
            const bool checked_crop = node.source_owner || node.kind == SceneNodeKind::emote_pending;
            return {node.image.get(),memo.world,node.bounds,checked_crop?no_source:node.source,
                memo.quad_tint,memo.quad_clip,node.sampling,node.shader.get(),nullptr,
                node.source_owner?nullptr:node.ordinary_mask.get(),node.style,
                checked_crop?no_source_rectangle:node.source_rectangle,node.surface_format,false,false,
                memo.quad_valid,receipt};
        });
    graph.entries.projection_admitted=eligible && graph.entries.validation_order && graph.entries.validation_order->accepts(limits);
}

// Iterative traversal bounds stack use even when the embedding raises max_depth.
template<class GraphView>
DrawList traverse(const GraphView& graph, const SceneLimits& limits, unsigned width, unsigned height,
                  Color clear, const SceneContent* content = nullptr,
                  std::vector<SceneDrawableGeometry>* geometry = nullptr, bool publish_matrices = true) {
    DrawList result{width, height, clear, {}};
    // Both callers validated this exact graph before entering. Consume the
    // proven order once, with only the ancestor transforms on the stack.
    // Geometry queries visit hidden subtrees but never publish their matrices.
    const auto& plan = graph.entries.validation_order;
    const auto count = graph.entries.size();
    if (count && (!plan || plan->visits.size() != count))
        throw std::logic_error("scene traversal has no validated order");
    std::vector<Visit> path;
    path.reserve(std::min(count, limits.max_depth));
    for (std::size_t i = 0; i < count;) {
        const auto& step = plan->visits[i++];
        if (!step.depth || step.depth > path.size() + 1)
            throw std::logic_error("inconsistent scene depth");
        if (step.depth > limits.max_depth) throw std::length_error("scene depth budget exceeded");
        path.resize(step.depth - 1);
        Visit visit = path.empty() ? Visit{scene_root, {}, {}, {}, true, 0} : path.back();
        const auto& item = graph.entries.indexed(step.index);
        const auto& entry = item.second;
        if (entry.parent != visit.id) throw std::logic_error("inconsistent scene parent");
        visit.id = item.first;
        visit.depth = step.depth;
        const auto& node = entry.node();
        visit.transform = compose_affine(visit.transform,node.properties.transform);
        // ExecuteOrDisplay updates the held matrix before its own visibility gate.
        // Validation and geometry inspection are not execution phases.
        if (publish_matrices && !geometry && visit.visible && node.properties.transform_active && node.matrix_cache)
            node.matrix_cache->update(visit.transform);
        visit.tint = modulate(visit.tint, node.properties);
        visit.visible = visit.visible && node.properties.visible && node.properties.transform_active;
        if (node.properties.clip)
            visit.clip = visit.clip ? intersect_pixels(*visit.clip, *node.properties.clip) : node.properties.clip;
        if ((visit.visible || geometry) && node.kind != SceneNodeKind::group && node.kind != SceneNodeKind::emote_pending) {
            const auto max_commands = geometry ? limits.max_nodes : limits.render.max_commands;
            const auto count = geometry ? geometry->size() : result.commands.size();
            if (count == max_commands) throw std::length_error("scene command budget exceeded");
            DrawQuad quad;
            capture_source(quad,node);
            quad.ordinary_mask = node.ordinary_mask;
            quad.ordinary_mask_transition = node.ordinary_mask_transition;
            quad.transform = visit.transform;
            quad.bounds = node.bounds;
            quad.source = node.source;
            quad.source_rectangle = node.source_rectangle;
            quad.tint = visit.tint;
            quad.clip = visit.clip;
            quad.sampling = node.sampling;
            quad.shader = node.shader;
            quad.style = node.style;
            quad.surface_format = node.surface_format;
            if (geometry) geometry->push_back({visit.id,visit.visible,std::move(quad)});
            else result.commands.push_back(std::move(quad));
        }
        if (content && visit.visible) {
            const auto found = content->find(visit.id);
            if (found != content->end()) {
                if (found->second.size() > limits.render.max_commands - result.commands.size())
                    throw std::length_error("scene content command budget exceeded");
                for (auto quad : found->second) {
                    if (!node.intermediate.enabled) apply_content_style(quad, node);
                    if (node.shader) {
                        if (quad.shader) throw std::logic_error("nested content shader composition is unsupported");
                        quad.shader = node.shader;
                    }
                    quad.transform = compose_affine(visit.transform, quad.transform);
                    quad.tint = {quad.tint.r * visit.tint.r, quad.tint.g * visit.tint.g,
                                 quad.tint.b * visit.tint.b, quad.tint.a * visit.tint.a};
                    if (visit.clip)
                        quad.clip = quad.clip ? intersect_pixels(*quad.clip, *visit.clip) : visit.clip;
                    result.commands.push_back(std::move(quad));
                }
            }
        }
        if (entry.children.empty()) continue;
        if (visit.visible || geometry) {
            path.push_back(visit);
        } else {
            while (i < count && plan->visits[i].depth > step.depth) ++i;
        }
    }
    validate_draw_list(result,limits.render);
    return result;
}
struct IntermediateBudget {
    std::size_t groups = 0, targets = 0, target_bytes = 0, texture_bytes = 0;
};
void charge_bytes(std::size_t& total, std::size_t bytes, std::size_t maximum,
                  const char* message) {
    if (total > maximum || bytes > maximum - total) throw std::length_error(message);
    total += bytes;
}
std::size_t target_bytes(PixelRect extent) {
    if (extent.width <= 0 || extent.height <= 0
        || std::size_t(extent.width) > std::numeric_limits<std::size_t>::max() / std::size_t(extent.height) / 4)
        throw std::length_error("intermediate target dimensions overflow");
    return std::size_t(extent.width) * std::size_t(extent.height) * 4;
}
// The same completed budget walk supplies the bounds used by the command
// builder. These plans live only for this flatten, with its actual content and
// attachment owners, and do not bypass separate Execute or Display clocks.
class AdmittedFrameTargets {
public:
    struct Target {
        const void* graph;
        const SceneContent* content;
        SceneNodeId node;
        IntermediateExtent extent;
        IntermediateAllocation allocation;
    };

    void add(Target target) noexcept {
        if (count_ < targets_.size()) targets_[count_++] = target;
    }

    const Target* find(const Graph& graph, const SceneContent* content, SceneNodeId node) const noexcept {
        for (std::size_t i = 0; i < count_; ++i) {
            const auto& target = targets_[i];
            if (target.graph == &graph && target.content == content && target.node == node)
                return &target;
        }
        return nullptr;
    }

private:
    // Larger embedding limits still work and can recompute uncached targets.
    std::array<Target, SceneLimits{}.max_intermediate_groups> targets_;
    std::size_t count_ = 0;
};

template<bool GraphEnvelopesValidated = false, class GraphView>
IntermediateBudget intermediate_budget(const GraphView& graph, const SceneLimits& limits,
                                       std::size_t final_bytes = 0,
                                       const SceneContent* content = nullptr,
                                       const std::vector<DrawQuad>* overlay = nullptr,
                                       const AttachmentViews* attachments = nullptr,
                                       const ProjectedTargets* projection = nullptr,
                                       AdmittedFrameTargets* admitted_targets = nullptr) {
    IntermediateBudget budget;
    detail::BorrowedPointerSet images;
    detail::BorrowedPointerSet masks;
    detail::BorrowedPointerSet ordinary_masks;
    detail::BorrowedPointerSet envelopes;
    std::size_t envelope_objects=0,envelope_bytes=0;
    const auto charge_image = [&](const std::shared_ptr<const RgbaImage>& image) {
        if (image && images.insert(image.get()))
            charge_bytes(budget.texture_bytes, image->pixels.capacity(), limits.render.max_texture_bytes,
                         "intermediate retained texture capacity budget exceeded");
    };
    const auto charge_source=[&](const std::shared_ptr<SurfaceSourceOwner>& source) {
        if (!source||!images.insert(source->pixel_backing_identity())) return;
        if (source->width()>limits.render.max_dimension||source->height()>limits.render.max_dimension)
            throw std::length_error("live scene source dimensions exceed render limits");
        charge_bytes(budget.texture_bytes,source->pixel_bytes(),limits.render.max_texture_bytes,
                     "live scene source pixel ownership exceeds the render budget");
    };
    const auto charge_mask = [&](const std::shared_ptr<const OrdinaryMaskImage>& mask) {
        if (mask) validate_ordinary_mask_image(*mask,limits.render); if (mask && !mask->extent_only && ordinary_masks.insert(mask.get())) {
            validate_ordinary_mask_image(*mask,limits.render);
            charge_bytes(budget.texture_bytes,mask->values.capacity(),limits.render.max_texture_bytes,
                         "intermediate retained ordinary mask capacity budget exceeded");
        }
    };
    const auto charge_quad = [&](const DrawQuad& quad) {
        charge_image(quad.image);
        if(quad.ordinary_cache){
            charge_image(quad.ordinary_cache->image());
            if(const auto* old=quad.ordinary_cache->retained_input()){charge_image(old->image);charge_mask(old->ordinary_mask);}
        }
        charge_mask(quad.ordinary_mask);
        if (quad.ordinary_mask_transition) charge_source(quad.ordinary_mask_transition->derived_surface());
        if (quad.shader) for (const auto& texture : quad.shader->textures) charge_image(texture.image);
        if (quad.rule_transition && quad.rule_transition->mask
            && masks.insert(quad.rule_transition->mask.get()))
            charge_bytes(budget.texture_bytes, quad.rule_transition->mask->values.capacity(),
                         limits.render.max_texture_bytes, "intermediate retained rule capacity budget exceeded");
    };
    detail::BorrowedPointerSet owners;
    std::set<std::pair<const void*,const SceneContent*>> contents;
    std::size_t owned_nodes=0,retained_commands=0,traversal_nodes=0;
    const auto charge_graph = [&](const auto& source,const SceneContent* local_content,
            SceneNodeId root,bool envelopes_validated) {
        bool without_intermediate_targets=false;
        if (owners.insert(&source)) {
            if (source.entries.size() > limits.max_nodes-owned_nodes)
                throw std::length_error("scene and attachment owned node budget exceeded");
            owned_nodes+=source.entries.size();
            without_intermediate_targets=true;
            for (const auto& entry : source.entries) {
                if (entry.second.node().intermediate.enabled) without_intermediate_targets=false;
                const auto& descriptor=entry.second.node().logical_envelope;
                if (descriptor && envelopes.insert(descriptor.get())) {
                    if (!envelopes_validated) validate_envelope(*descriptor,limits);
                    charge_bytes(envelope_objects,descriptor->objects.size(),limits.max_envelope_objects,
                                 "scene/attachment logical envelope object budget exceeded");
                    charge_bytes(envelope_bytes,sizeof(SceneLogicalEnvelope),limits.max_envelope_bytes,
                                 "scene/attachment logical envelope metadata budget exceeded");
                    charge_bytes(envelope_bytes,descriptor->objects.capacity()*sizeof(SceneLogicalEnvelopeObject),
                                 limits.max_envelope_bytes,"scene/attachment logical envelope metadata budget exceeded");
                }
                charge_image(entry.second.node().image);
                if(entry.second.node().ordinary_cache){
                    charge_image(entry.second.node().ordinary_cache->image());
                    if(const auto* old=entry.second.node().ordinary_cache->retained_input()){charge_image(old->image);charge_mask(old->ordinary_mask);}
                }
                charge_source(entry.second.node().source_owner);
                if (entry.second.node().intermediate_allocation)
                    charge_source(entry.second.node().intermediate_allocation->surface);
                if (entry.second.node().ordinary_mask_transition)
                    charge_source(entry.second.node().ordinary_mask_transition->derived_surface());
                charge_mask(entry.second.node().ordinary_mask);
                charge_mask(entry.second.node().intermediate.mask);
                if (entry.second.node().shader)
                    for (const auto& texture : entry.second.node().shader->textures) charge_image(texture.image);
            }
        }
        if (local_content && contents.emplace(&source,local_content).second)
            for (const auto& item : *local_content) {
                (void)require(source,item.first);
                if (item.second.size() > limits.render.max_commands-retained_commands)
                    throw std::length_error("scene and attachment retained content budget exceeded");
                retained_commands+=item.second.size();
                for (const auto& quad : item.second) charge_quad(quad);
            }
        if constexpr (GraphEnvelopesValidated) {
            if (projection && projection->fits && !content && !overlay && !attachments && root==scene_root) {
                charge_bytes(traversal_nodes,source.entries.size(),limits.max_nodes,
                             "scene attachment traversal node budget exceeded");
                budget.groups=projection->groups;
                budget.targets=projection->targets;
                budget.target_bytes=projection->bytes;
                return;
            }
        }
        // The complete resource/content scan above is never cached. If it
        // found no enabled targets, an admitted full topology contributes only
        // its exact traversal count. Partial roots and repeated attachments
        // still walk in the original order and charge every occurrence.
        if (root==scene_root && without_intermediate_targets
            && (source.entries.empty() || source.entries.validation_order)) {
            charge_bytes(traversal_nodes,source.entries.size(),limits.max_nodes,
                         "scene attachment traversal node budget exceeded");
            return;
        }
        auto pending=root == scene_root ? source.roots : std::vector<SceneNodeId>{root};
        while (!pending.empty()) {
            if (++traversal_nodes > limits.max_nodes)
                throw std::length_error("scene attachment traversal node budget exceeded");
            const auto id=pending.back(); pending.pop_back();
            const auto& entry=require(source,id);
            if (entry.node().intermediate.enabled && active_graph_transform(source,id)) {
                if (++budget.groups > limits.max_intermediate_groups)
                    throw std::length_error("intermediate group count budget exceeded");
                const auto extent=intermediate_extent(source,id,limits,local_content);
                const auto allocated=intermediate_allocation(entry.node(),extent);
                if (admitted_targets) admitted_targets->add({&source, local_content, id, extent, allocated});
                if (allocated.width && allocated.height) {
                    ++budget.targets;
                    charge_bytes(budget.target_bytes,target_bytes({0,0,int(allocated.width),int(allocated.height)}),
                                 limits.max_intermediate_bytes,"intermediate aggregate target budget exceeded");
                }
            }
            pending.insert(pending.end(),entry.children.begin(),entry.children.end());
        }
    };
    charge_graph(graph,content,scene_root,GraphEnvelopesValidated);
    if (attachments) for (const auto& item : *attachments)
        charge_graph(*item.second,item.first->content.get(),item.first->subtree_root,false);
    if (overlay) {
        if (overlay->size() > limits.render.max_commands-retained_commands)
            throw std::length_error("scene and attachment retained overlay budget exceeded");
        for (const auto& quad : *overlay) charge_quad(quad);
    }
    const auto textures = images.size() + masks.size() + ordinary_masks.size();
    if (textures > limits.render.max_textures)
        throw std::length_error("scene aggregate texture count budget exceeded");
    if (!budget.targets) return budget;
    if (budget.targets > limits.render.max_textures - textures)
        throw std::length_error("intermediate aggregate texture count budget exceeded");
    charge_bytes(budget.texture_bytes, budget.target_bytes, limits.render.max_texture_bytes,
                 "intermediate aggregate texture capacity budget exceeded");
    charge_bytes(budget.target_bytes, final_bytes, limits.max_intermediate_bytes,
                 "intermediate targets and final frame budget exceeded");
    return budget;
}
template<class GraphView>
void validate_graph(const GraphView& graph, const SceneLimits& limits,
                    std::size_t appended_root = ValidationOrder::no_parent,
                    RetainedImageProjection images = RetainedImageProjection::validate) {
    if (graph.entries.size() > limits.max_nodes) throw std::length_error("scene node budget exceeded");
    for (auto id : graph.roots)
        if (require(graph, id).parent != scene_root) throw std::logic_error("inconsistent scene root");
    for (const auto& item : graph.entries)
        if (item.second.node().shader && item.second.node().kind == SceneNodeKind::group
            && !item.second.children.empty() && !item.second.node().intermediate.enabled)
            throw std::logic_error("shader on a child group requires an explicit intermediate consumer");
    // A tiny validation frame checks all retained images, including hidden nodes,
    // while flatten's command limit applies only to actual drawable output.
    ProjectedTargets targets;
    validate_graph_projection(graph,limits,targets,appended_root,images);
    // Projection just checked each envelope at its actual depth. Recount
    // capacities and all live resources without rewalking those same objects.
    (void)intermediate_budget<true>(graph,limits,0,nullptr,nullptr,nullptr,&targets);
}
bool retained_image_layouts_match(const Graph& source, std::size_t removed, const SceneLimits& limits) noexcept {
    const auto& visits=source.entries.validation_order->visits;
    for (std::size_t i=0;i<visits.size();) {
        const auto next=visits[i].next_live;
        if (next==visits.size()) break;
        const auto index=visits[next].index;
        i=next+1;
        if (index==removed) continue;
        const auto& entry=source.entries.indexed(index).second;
        const auto& node=entry.node();
        if (!has_independent_image(node)) continue;
        const auto& image=*node.image;
        const auto& memo=entry.memo();
        if (!memo.node_valid || !memo.quad_valid
            || image.width!=memo.image_width || image.height!=memo.image_height
            || image.width>limits.render.max_dimension || image.height>limits.render.max_dimension
            || (image.texture_alpha!=TextureAlphaRole::coverage
                && image.texture_alpha!=TextureAlphaRole::rgbx_padding)
            || image.pixels.size()!=std::size_t(memo.image_width)*memo.image_height*4) return false;
    }
    return true;
}
void validate_local_graph(const PlacedGraph& graph,const SceneLimits& limits,std::size_t appended,
                          RetainedImageProjection images) {
    if (images==RetainedImageProjection::admitted) {
        try {
            validate_graph(graph,limits,appended,images);
            return;
        } catch (const std::logic_error&) {
            // The aggregate pass still charges every retained capacity and
            // identity. Repeat a rejection in full draw order, where a
            // texture budget error can precede a later resource error.
            graph.entries.projection_admitted=false;
            appended=ValidationOrder::no_parent;
        }
    }
    validate_graph(graph,limits,appended);
}

struct PassOrigin { double x = 0, y = 0; };
PixelRect relative_clip(PixelRect clip, PassOrigin origin) {
    // Frame clips cover texel centers in each pass. Preserve the fractional
    // origin until this discrete coverage decision; never truncate geometry.
    const auto x = std::ceil(double(clip.x) - origin.x - .5);
    const auto y = std::ceil(double(clip.y) - origin.y - .5);
    if (x < std::numeric_limits<int>::min() || x > std::numeric_limits<int>::max()
        || y < std::numeric_limits<int>::min() || y > std::numeric_limits<int>::max())
        throw std::length_error("intermediate frame clip translation overflow");
    clip.x = static_cast<int>(x); clip.y = static_cast<int>(y);
    return clip;
}
struct GroupPass {
    DrawList draw;
    PassOrigin origin;
    std::size_t parent = 0, composite = 0;
    unsigned raw_format = 1;
    bool automatic_extent = false;
    std::shared_ptr<const OrdinaryMaskImage> final_mask;
    std::optional<PixelRect> final_source;
    Affine2D frame_transform;
    std::optional<FloatRect> final_source_rectangle;
    std::shared_ptr<SceneIntermediateAllocationState> output_owner;
};
struct PassVisit {
    Visit state;
    std::size_t pass = 0;
    const Graph* graph = nullptr;
    const SceneContent* content = nullptr;
    bool is_command = false;
};
bool translation_only(Affine2D transform) {
    return transform.a == 1 && transform.b == 0 && transform.c == 0 && transform.d == 1;
}
PixelRect parent_clip_to_frame(PixelRect clip, Affine2D transform) {
    if (clip.width < 0 || clip.height < 0 || transform.b != 0 || transform.c != 0)
        throw std::logic_error("attachment clip requires an axis-aligned parent mapping");
    const auto x0=transform.a*clip.x+transform.tx,x1=transform.a*(double(clip.x)+clip.width)+transform.tx;
    const auto y0=transform.d*clip.y+transform.ty,y1=transform.d*(double(clip.y)+clip.height)+transform.ty;
    const auto left=std::ceil(std::min(x0,x1)-.5),right=std::ceil(std::max(x0,x1)-.5);
    const auto top=std::ceil(std::min(y0,y1)-.5),bottom=std::ceil(std::max(y0,y1)-.5);
    for (const auto value : {left,right,top,bottom})
        if (!std::isfinite(value) || value < std::numeric_limits<int>::min() || value > std::numeric_limits<int>::max())
            throw std::length_error("attachment clip exceeds integer frame domain");
    if (right-left > std::numeric_limits<int>::max() || bottom-top > std::numeric_limits<int>::max())
        throw std::length_error("attachment clip extent exceeds integer domain");
    return {int(left),int(top),int(right-left),int(bottom-top)};
}

// Original software rasterization of the pinned native default-mode target
// equations. Geometry/sampling follow the project's CPU raster contract;
// channel precision and raster coverage are not official GPU pixel evidence.
using RasterReal = long double;
RasterReal product_difference(RasterReal a, RasterReal b, RasterReal c, RasterReal d) {
    const auto first = a*b, second = c*d;
    return first-second + (std::fma(a,b,-first)-std::fma(c,d,-second));
}
unsigned char raw_channel(RasterReal bytes) {
    return static_cast<unsigned char>(std::floor(std::clamp(bytes,RasterReal(0),RasterReal(255))+.5L));
}
struct RawInverse {
    RasterReal a,b,c,d,denominator,tx,ty;
    bool map(RasterReal x, RasterReal y, RasterReal& local_x, RasterReal& local_y) const {
        x -= tx; y -= ty;
        local_x = product_difference(d,x,c,y)/denominator;
        local_y = product_difference(a,y,b,x)/denominator;
        return std::isfinite(local_x) && std::isfinite(local_y);
    }
};
bool raw_inverse(Affine2D transform, RawInverse& result) {
    const auto scale = std::max({std::abs(RasterReal(transform.a)),std::abs(RasterReal(transform.b)),
                                 std::abs(RasterReal(transform.c)),std::abs(RasterReal(transform.d))});
    if (scale == 0) return false;
    const RasterReal a=transform.a/scale,b=transform.b/scale,c=transform.c/scale,d=transform.d/scale;
    const auto denominator = scale*product_difference(a,d,b,c);
    if (denominator == 0 || !std::isfinite(denominator)) return false;
    result = {a,b,c,d,denominator,transform.tx,transform.ty};
    return true;
}
PixelRect raw_area(const DrawQuad& quad, unsigned width, unsigned height) {
    const auto& t=quad.transform; const auto& r=quad.bounds;
    RasterReal left=width,top=height,right=0,bottom=0;
    for (RasterReal x : {RasterReal(r.x),RasterReal(r.x)+r.width})
        for (RasterReal y : {RasterReal(r.y),RasterReal(r.y)+r.height}) {
            const RasterReal fx=t.a*x+t.c*y+t.tx,fy=t.b*x+t.d*y+t.ty;
            left=std::min(left,fx); top=std::min(top,fy);
            right=std::max(right,fx); bottom=std::max(bottom,fy);
        }
    const auto x0=static_cast<int>(std::floor(std::clamp(left,RasterReal(0),RasterReal(width))));
    const auto y0=static_cast<int>(std::floor(std::clamp(top,RasterReal(0),RasterReal(height))));
    const auto x1=static_cast<int>(std::ceil(std::clamp(right,RasterReal(0),RasterReal(width))));
    const auto y1=static_cast<int>(std::ceil(std::clamp(bottom,RasterReal(0),RasterReal(height))));
    const PixelRect area{x0,y0,x1-x0,y1-y0};
    return quad.clip ? intersect_pixels(area,*quad.clip) : area;
}
std::array<RasterReal,4> raw_sample(const RgbaImage& image, RasterReal x, RasterReal y) {
    x=std::clamp(x,RasterReal(0),RasterReal(image.width-1));
    y=std::clamp(y,RasterReal(0),RasterReal(image.height-1));
    const auto x0=std::size_t(std::floor(x)),y0=std::size_t(std::floor(y));
    const auto x1=std::min(x0+1,std::size_t(image.width-1));
    const auto y1=std::min(y0+1,std::size_t(image.height-1));
    const RasterReal fx=x-x0,fy=y-y0;
    std::array<RasterReal,4> sampled{};
    for (std::size_t c=0;c<4;++c) {
        const auto top=image.pixels[(y0*image.width+x0)*4+c]*(1-fx)
                      +image.pixels[(y0*image.width+x1)*4+c]*fx;
        const auto bottom=image.pixels[(y1*image.width+x0)*4+c]*(1-fx)
                         +image.pixels[(y1*image.width+x1)*4+c]*fx;
        sampled[c]=(top*(1-fy)+bottom*fy)/255;
    }
    return sampled;
}
RasterReal raw_mask_sample(const OrdinaryMaskImage& mask, RasterReal x, RasterReal y) {
    x=std::clamp(x,RasterReal(0),RasterReal(mask.width-1));
    y=std::clamp(y,RasterReal(0),RasterReal(mask.height-1));
    const auto x0=std::size_t(std::floor(x)),y0=std::size_t(std::floor(y));
    const auto x1=std::min(x0+1,std::size_t(mask.width-1));
    const auto y1=std::min(y0+1,std::size_t(mask.height-1));
    const RasterReal fx=x-x0,fy=y-y0;
    const auto top=mask.values[y0*mask.width+x0]*(1-fx)+mask.values[y0*mask.width+x1]*fx;
    const auto bottom=mask.values[y1*mask.width+x0]*(1-fx)+mask.values[y1*mask.width+x1]*fx;
    return (top*(1-fy)+bottom*fy)/255;
}
bool software_rgbx_pass(const DrawList& draw, unsigned raw_format) {
    return raw_format == 1 && std::any_of(draw.commands.begin(), draw.commands.end(), [](const DrawQuad& quad) {
        return quad.style.mode != LayerBlendMode::normal
            || (quad.image && quad.image->texture_alpha == TextureAlphaRole::rgbx_padding);
    });
}
void validate_intermediate_pass(const DrawList& draw, RenderLimits limits) {
    validate_draw_list(draw,limits);
    for (const auto& quad : draw.commands) {
        if (quad.style.mode != LayerBlendMode::normal) {
            if (!quad.image || (quad.surface_format != 1 && quad.surface_format != 2))
                throw std::invalid_argument("software intermediate blend requires an actual RGBX/RGBA source");
            if (quad.ordinary_mask || quad.style.negative || quad.style.grayscale
                || quad.tint.r != 1 || quad.tint.g != 1 || quad.tint.b != 1)
                throw std::invalid_argument("software intermediate blend effect/mask/tint combinations are unsupported");
            if (quad.tint.a < 0 || quad.tint.a > 1)
                throw std::invalid_argument("software intermediate blend global alpha is outside the supported byte-weight domain");
        }
        if (quad.shader) throw std::logic_error("custom shaders in a software intermediate pass are unsupported");
        else if (quad.rule_transition)
            throw std::logic_error("rule coverage in a software intermediate pass is unsupported");
    }
}
void blend_raw(unsigned char* destination, const std::array<RasterReal,4>& sampled,
               Color tint, unsigned raw_format) {
    const RasterReal alpha = sampled[3] * tint.a;
    const std::array<RasterReal,3> color{tint.r,tint.g,tint.b};
    if (raw_format == 1) {
        for (std::size_t channel=0; channel<3; ++channel)
            destination[channel] = raw_channel(sampled[channel] * color[channel] * alpha * 255
                                               + destination[channel] * (1-alpha));
        destination[3] = raw_channel(alpha * alpha * 255 + destination[3]);
        return;
    }
    const RasterReal background_alpha = RasterReal(destination[3]) / 255;
    const RasterReal retained_alpha = background_alpha * (1-alpha);
    const RasterReal output_alpha = retained_alpha + alpha;
    if (output_alpha == 0) {
        // The pinned shaders leave 0/0 unguarded. Transparent black is the
        // project's finite-value policy, not an observed native driver result.
        std::fill(destination, destination+4, 0);
        return;
    }
    // Each destination texel is written once by this quad and reads no other
    // texel. Reading its pre-write value is therefore equivalent to the native
    // per-draw background snapshot, without a second software texture copy.
    for (std::size_t channel=0; channel<3; ++channel)
        destination[channel] = raw_channel((destination[channel] * retained_alpha
            + sampled[channel] * color[channel] * alpha * 255) / output_alpha);
    destination[3] = raw_channel(output_alpha * 255);
}
RgbaImage render_intermediate(const DrawList& draw, unsigned raw_format, RenderLimits limits) {
    if (raw_format != 1 && raw_format != 2)
        throw std::invalid_argument("unknown intermediate target raw format");
    validate_intermediate_pass(draw,limits);
    const bool literal_rgbx = software_rgbx_pass(draw, raw_format);
    PreparedOrdinaryMaskDraws ordinary_masks(draw, limits);
    PreparedOrdinaryLayerCaches ordinary_caches(draw,ordinary_masks,limits);
    RgbaImage target{draw.width,draw.height,{}};
    target.pixels.resize(std::size_t(draw.width)*draw.height*4,0);
    if (literal_rgbx) target.texture_alpha = TextureAlphaRole::rgbx_padding;
    for (const auto& quad : draw.commands) {
        const auto& r=quad.bounds;
        if (!r.width || !r.height || !quad.tint.a) continue;
        FloatRect source{0,0,0,0};
        if (quad.image) {
            source=image_source_rectangle(quad);
            if (!source.width || !source.height) continue;
        }
        RawInverse inverse{};
        if (!raw_inverse(quad.transform,inverse)) continue;
        const auto area=raw_area(quad,draw.width,draw.height);
        ordinary_caches.begin(quad,area);
        for (int y=area.y;y<area.y+area.height;++y) for (int x=area.x;x<area.x+area.width;++x) {
            RasterReal lx=0,ly=0;
            if (!inverse.map(RasterReal(x)+.5L,RasterReal(y)+.5L,lx,ly)
                || lx<r.x || ly<r.y || lx>=RasterReal(r.x)+r.width || ly>=RasterReal(r.y)+r.height) continue;
            std::array<RasterReal,4> sampled{1,1,1,1};
            const RasterReal u=(lx-r.x)/r.width,v=(ly-r.y)/r.height;
            if (!std::isfinite(u) || !std::isfinite(v)) continue;
            if (quad.image) {
                if (quad.sampling==Sampling::linear) {
                    sampled=raw_sample(*quad.image,source.x+u*source.width-.5L,source.y+v*source.height-.5L);
                } else {
                    const auto sx=std::size_t(std::clamp(std::floor(source.x+u*source.width),RasterReal(0),RasterReal(quad.image->width-1)));
                    const auto sy=std::size_t(std::clamp(std::floor(source.y+v*source.height),RasterReal(0),RasterReal(quad.image->height-1)));
                    const auto* texel=quad.image->pixels.data()+(sy*quad.image->width+sx)*4;
                    for (std::size_t c=0;c<4;++c) sampled[c]=RasterReal(texel[c])/255;
                }
            }
            if (quad.image && quad.image->texture_alpha == TextureAlphaRole::rgbx_padding) sampled[3] = 1;
            if (quad.ordinary_mask) {
                const auto& mask=*quad.ordinary_mask;
                const RasterReal mx=quad.image ? source.x+u*source.width-.5L : u*mask.width-.5L;
                const RasterReal my=quad.image ? source.y+v*source.height-.5L : v*mask.height-.5L;
                if (const auto* derived = ordinary_masks.sample(quad))
                    sampled[3] *= sample_ordinary_mask_transition(*derived, mx, my);
                else sampled[3]*=raw_mask_sample(mask,mx,my);
            }
            if(quad.ordinary_cache){
                const auto bytes=ordinary_caches.capture(quad,x,y,{raw_channel(sampled[0]*255),
                    raw_channel(sampled[1]*255),raw_channel(sampled[2]*255),raw_channel(sampled[3]*255)});
                for(unsigned c=0;c<4;++c)sampled[c]=RasterReal(bytes[c])/255;
            }
            if (quad.style.negative) for (unsigned c=0;c<3;++c) sampled[c]=1-sampled[c];
            if (quad.style.grayscale) {
                const float gray=float(sampled[0])*0.298912f+float(sampled[1])*0.586611f+float(sampled[2])*0.114478f;
                sampled[0]=sampled[1]=sampled[2]=std::clamp(RasterReal(gray),RasterReal(0),RasterReal(1));
            }
            auto* destination=target.pixels.data()+(std::size_t(y)*draw.width+x)*4;
            if (quad.style.mode == LayerBlendMode::normal && !literal_rgbx)
                blend_raw(destination,sampled,quad.tint,raw_format);
            else {
                CpuSurfacePixel foreground{}, background{};
                const std::array<RasterReal,3> tint{quad.tint.r,quad.tint.g,quad.tint.b};
                for (unsigned c=0;c<4;++c) foreground[c]=raw_channel(sampled[c]*(c<3 ? tint[c] : 1)*255);
                std::copy(destination,destination+4,background.begin());
                const auto global=unsigned(std::floor(RasterReal(quad.tint.a)*255+.5L));
                CpuSurfaceBlend operation{quad.style.mode,
                    global==255 ? std::optional<unsigned>{} : std::optional<unsigned>{global}, quad.style.color_key};
                const auto result=blend_cpu_surface_pixel(background,foreground,
                    static_cast<CpuSurfaceFormat>(raw_format),
                    quad.ordinary_mask ? CpuSurfaceFormat::rgba : static_cast<CpuSurfaceFormat>(quad.surface_format),operation);
                std::copy(result.begin(),result.end(),destination);
            }
        }
    }
    // These are literal sampled RGBA channels, not an associated PixelFrame.
    // Raw1 RGB may exceed alpha; raw2 has already normalized the blend result.
    // Neither format receives an additional divide-by-alpha conversion.
    ordinary_caches.publish();
    ordinary_masks.publish();
    return target;
}

struct RasterCacheEntry {
    unsigned raw_format = 1;
    std::shared_ptr<const DrawList> inputs;
    std::shared_ptr<const RgbaImage> output;
    std::shared_ptr<SurfaceSourceOwner> source;
    std::uint64_t source_revision = 0;
    std::weak_ptr<SceneIntermediateAllocationState> output_owner;
    std::shared_ptr<SceneIntermediateRenderer> renderer;
    RenderLimits completed_limits;
};
struct RasterCacheState {
    SceneRasterCacheLimits limits;
    std::vector<RasterCacheEntry> entries;
    SceneRasterCacheStats stats;
};
struct PreflightOwners {
    std::map<const SceneIntermediateAllocationState*, std::shared_ptr<SceneIntermediateAllocationState>> allocations;
    std::map<const OrdinaryLayerCacheOwner*, std::shared_ptr<OrdinaryLayerCacheOwner>> layers;
    std::map<const OrdinaryMaskTransitionOwner*, std::shared_ptr<OrdinaryMaskTransitionOwner>> masks;

    template<class Owner>
    static std::shared_ptr<Owner> isolate(std::map<const Owner*, std::shared_ptr<Owner>>& copies,
                                         const std::shared_ptr<Owner>& owner) {
        if (!owner) return {};
        if (const auto found = copies.find(owner.get()); found != copies.end()) return found->second;
        return copies.emplace(owner.get(), std::make_shared<Owner>(*owner)).first->second;
    }
};
struct PreflightCache {
    const RasterCacheState* retained;
    PreflightOwners* isolated = nullptr;
};
bool immutable_preflight_image(const std::shared_ptr<const RgbaImage>& image) noexcept {
    return image && image->pixels.content_available()
        && image->immutable_self.lock().get() == image.get()
        && !image.owner_before(image->immutable_self) && !image->immutable_self.owner_before(image);
}
bool eligible_preflight_draw(const DrawList& draw, const SceneIntermediateRenderer& renderer) {
    bool shader_pass = false;
    for (const auto& quad : draw.commands) {
        if (quad.rule_transition || quad.ordinary_mask || quad.ordinary_mask_transition
            || quad.style.mode == LayerBlendMode::color_key || quad.style.mask_vague != -1 || quad.style.mask_step)
            return false;
        if (!quad.shader) continue;
        if (!renderer.allows_exact_shader_preflight_reuse()
            || quad.shader->immutable_self.lock().get() != quad.shader.get()
            || quad.shader.owner_before(quad.shader->immutable_self)
            || quad.shader->immutable_self.owner_before(quad.shader)) return false;
        for (const auto& sampler : quad.shader->textures)
            if (!immutable_preflight_image(sampler.image)) return false;
        shader_pass = true;
    }
    if (!shader_pass) return true;
    // A user shader can also sample the backdrop written by any earlier
    // command. Every foreground contributing to this pass must be immutable.
    return std::all_of(draw.commands.begin(),draw.commands.end(),[](const DrawQuad& quad) {
        return (!quad.image || immutable_preflight_image(quad.image))
            && (!quad.source_owner || (!quad.source_owner->editing()
                && quad.captured_source_revision == quad.source_owner->revision()));
    });
}
bool equivalent_preflight_draws(const DrawList& prior,const DrawList& draw) {
    if(prior.width!=draw.width || prior.height!=draw.height || prior.commands.size()!=draw.commands.size())return false;
    for(std::size_t i=0;i<draw.commands.size();++i) {
        const auto& a=prior.commands[i];const auto& b=draw.commands[i];
        // SceneRasterCache retains immutable DrawList images. Matching a raw
        // address alone does not establish the same retained lifetime.
        if(a.image.get()!=b.image.get() || a.image.owner_before(b.image) || b.image.owner_before(a.image)
                || a.source_owner.owner_before(b.source_owner) || b.source_owner.owner_before(a.source_owner))
            return false;
    }
    if(equivalent_draw_list(prior,draw))return true;
    // Independent Scene copies clone the ordinary CPU raster memo. An opted-in
    // backend does not consume it. Preserve the common comparison for every
    // other field, including captured Source revisions, order and resolutions.
    try {
        auto a=prior,b=draw;
        for(auto& quad:a.commands)quad.ordinary_cache.reset();
        for(auto& quad:b.commands)quad.ordinary_cache.reset();
        return equivalent_draw_list(a,b);
    } catch(const std::bad_alloc&) { return false; } // Optional metadata comparison.
}
std::shared_ptr<const RgbaImage> prior_display_output(const RasterCacheState* retained,
        std::size_t index,const DrawList& draw,unsigned format,RenderLimits limits,
        const std::shared_ptr<SceneIntermediateRenderer>& renderer) {
    if(!retained || index>=retained->entries.size() || !renderer || !renderer->allows_exact_preflight_reuse())
        return {};
    const auto& entry=retained->entries[index];
    if(entry.raw_format!=format || entry.renderer!=renderer || entry.renderer.owner_before(renderer)
            || renderer.owner_before(entry.renderer) || !entry.output || !entry.inputs || !entry.source
            || !entry.output->pixels.content_available()
            || entry.output_owner.expired() || entry.source->editing() || entry.source->revision()!=entry.source_revision)
        return {};
    const auto backing=entry.source->rgba_image();
    if(backing!=entry.output || backing.owner_before(entry.output) || entry.output.owner_before(backing))return {};
    // A previous GPU admission cannot stand in for a new, tighter budget.
    const auto& old=entry.completed_limits;
    if(limits.max_dimension<old.max_dimension || limits.max_frame_bytes<old.max_frame_bytes
            || limits.max_commands<old.max_commands || limits.max_textures<old.max_textures
            || limits.max_texture_bytes<old.max_texture_bytes || !eligible_preflight_draw(draw,*renderer))
        return {};
    return equivalent_preflight_draws(*entry.inputs,draw) ? entry.output : nullptr;
}
struct CacheFootprint { std::size_t pixels = 0, metadata = 0; };
bool cache_footprint(const std::vector<RasterCacheEntry>& first,
                     const std::vector<RasterCacheEntry>* second,
                     SceneRasterCacheLimits limits, CacheFootprint& result) {
    result = {};
    const auto charge = [](std::size_t& total, std::size_t bytes, std::size_t maximum) {
        if (bytes > maximum - total) return false;
        total += bytes;
        return true;
    };
    std::set<const void*> images;
    std::set<const SurfaceSourceOwner*> source_owners;
    std::set<const DrawList*> keys;
    std::set<const OrdinaryMaskImage*> masks;
    const auto image = [&](const std::shared_ptr<const RgbaImage>& owned) {
        return !owned || !images.insert(owned.get()).second
            || charge(result.pixels, owned->pixels.capacity(), limits.max_pixel_bytes);
    };
    const auto source = [&](const auto& owner) {
        if (!owner) return true;
        if (source_owners.insert(owner.get()).second
            && !charge(result.metadata, owner->metadata_bytes(), limits.max_metadata_bytes)) return false;
        return !images.insert(owner->pixel_backing_identity()).second
            || charge(result.pixels, owner->pixel_bytes(), limits.max_pixel_bytes);
    };
    const auto entries = [&](const std::vector<RasterCacheEntry>& values) {
        if (values.capacity() > limits.max_metadata_bytes / sizeof(RasterCacheEntry)
            || !charge(result.metadata, values.capacity() * sizeof(RasterCacheEntry), limits.max_metadata_bytes))
            return false;
        for (const auto& entry : values) {
            if (!image(entry.output) || !source(entry.source)) return false;
            if (!keys.insert(entry.inputs.get()).second) continue;
            const auto& draw = *entry.inputs;
            if (!charge(result.metadata, sizeof(DrawList), limits.max_metadata_bytes)
                || draw.commands.capacity() > limits.max_metadata_bytes / sizeof(DrawQuad)
                || !charge(result.metadata, draw.commands.capacity() * sizeof(DrawQuad), limits.max_metadata_bytes))
                return false;
            // The cache owns all samplers strongly; masks retain both their dense
            // alpha pixels and bounded resource descriptors once per identity.
            for (const auto& quad : draw.commands) {
                if (!image(quad.image) || !source(quad.source_owner)) return false;
                if (quad.ordinary_mask && masks.insert(quad.ordinary_mask.get()).second) {
                    const auto& mask=*quad.ordinary_mask;
                    if (!charge(result.pixels,mask.values.capacity(),limits.max_pixel_bytes)
                        || !charge(result.pixels,mask.retained_source_bytes,limits.max_pixel_bytes)
                        || !charge(result.metadata,sizeof(OrdinaryMaskImage),limits.max_metadata_bytes)
                        || !charge(result.metadata,mask.requested_resource.capacity(),limits.max_metadata_bytes)
                        || !charge(result.metadata,mask.resolved_resource.capacity(),limits.max_metadata_bytes)) return false;
                }
            }
        }
        return true;
    };
    return entries(first) && (!second || entries(*second));
}
void cache_counter(std::uint64_t& counter, std::size_t amount) noexcept {
    const auto maximum = std::numeric_limits<std::uint64_t>::max();
    counter = amount > maximum - counter ? maximum : counter + amount;
}
class RasterCacheCandidate {
    RasterCacheState* live_;
    std::shared_ptr<SceneIntermediateRenderer> renderer_;
    std::vector<RasterCacheEntry> entries_;
    bool retain_ = true;
    std::size_t visits_ = 0, hits_ = 0, misses_ = 0, rasterized_ = 0;
public:
    explicit RasterCacheCandidate(RasterCacheState* live, std::size_t count,
            std::shared_ptr<SceneIntermediateRenderer> renderer = {}) : live_(live),renderer_(std::move(renderer)) {
        if (!live_) { retain_ = false; return; }
        if (count > live_->limits.max_entries
            || count > live_->limits.max_metadata_bytes / sizeof(RasterCacheEntry)) {
            retain_ = false;
            return;
        }
        try { entries_.reserve(count); }
        catch (const std::bad_alloc&) { retain_ = false; }
    }
    std::shared_ptr<const RgbaImage> lookup(const DrawList& draw, unsigned format,
            std::shared_ptr<SurfaceSourceOwner>* output_source = nullptr, SurfaceCache* ledger = nullptr,
            const std::shared_ptr<SceneIntermediateAllocationState>& output_owner = {}) {
        const auto index = visits_++;
        if (live_ && index < live_->entries.size()) {
            const auto& entry = live_->entries[index];
            if (entry.raw_format == format && entry.renderer == renderer_
                && (!output_source || (entry.source && !entry.source->editing()
                    && entry.source->revision() == entry.source_revision
                    && ledger && ledger->source_for_image(entry.output) == entry.source
                    && output_owner && entry.output_owner.lock() == output_owner))
                && equivalent_draw_list(*entry.inputs, draw)) {
                if (output_source) *output_source = entry.source;
                ++hits_;
                if (retain_) entries_.push_back(entry); // Reserved bounded storage.
                return entry.output;
            }
        }
        ++misses_;
        return {};
    }
    std::shared_ptr<const DrawList> rasterized(DrawList& draw, unsigned format, const std::shared_ptr<const RgbaImage>& output,
            const std::shared_ptr<SurfaceSourceOwner>& source = {},
            const std::shared_ptr<SceneIntermediateAllocationState>& output_owner = {}, RenderLimits limits = {}) {
        ++rasterized_;
        if (!retain_) return {};
        // Reuse traversal's already-owned metadata storage. Failure in optional
        // key retention does not turn a successfully rasterized frame into error.
        try {
            auto inputs=std::make_shared<const DrawList>(std::move(draw));
            entries_.push_back({format,inputs,output,source,
                source ? source->revision() : 0,output_owner,renderer_,limits});
            return inputs;
        }
        catch (const std::bad_alloc&) {
            std::vector<RasterCacheEntry>().swap(entries_);
            retain_ = false;
        }
        return {};
    }
    void publish() noexcept {
        if (!live_) return;
        CacheFootprint owned, peak;
        if (retain_) {
            try {
                retain_ = cache_footprint(entries_, &live_->entries, live_->limits, peak)
                    && cache_footprint(entries_, nullptr, live_->limits, owned);
            } catch (const std::bad_alloc&) { retain_ = false; }
        }
        cache_counter(live_->stats.hits, hits_);
        cache_counter(live_->stats.misses, misses_);
        cache_counter(live_->stats.rasterized_passes, rasterized_);
        if (retain_) {
            live_->entries.swap(entries_);
            live_->stats.entries = live_->entries.size();
            live_->stats.pixel_bytes = owned.pixels;
            live_->stats.metadata_bytes = owned.metadata;
        } else {
            std::vector<RasterCacheEntry>().swap(live_->entries);
            live_->stats.entries = live_->stats.pixel_bytes = live_->stats.metadata_bytes = 0;
            cache_counter(live_->stats.retention_skips, 1);
        }
    }
};

DrawList traverse_intermediate(const Graph& graph, const SceneLimits& limits,
                              unsigned width, unsigned height, Color clear,
                              const SceneContent* content = nullptr,
                              const std::vector<DrawQuad>* overlay = nullptr,
                              RasterCacheState* cache = nullptr,
                              const SceneAttachments* attachments = nullptr,
                              const AttachmentViews* attachment_views = nullptr,
                              SurfaceCache* outputs = nullptr,
                              SceneSurfaceOutputPublication* publication = nullptr,
                              const std::shared_ptr<SceneIntermediateRenderer>& renderer = {},
                              const PreflightCache* preflight = nullptr) {
    const auto overlay_count = overlay ? overlay->size() : 0;
    if (overlay_count > limits.render.max_commands)
        throw std::length_error("scene overlay command budget exceeded");
    const auto maximum_commands = limits.render.max_commands - overlay_count;
    const auto direct = [&] {
        (void)intermediate_budget(graph, limits, 0, content, overlay);
        auto result = traverse(graph, limits, width, height, clear, content, nullptr, !preflight);
        if (result.commands.size() > maximum_commands)
            throw std::length_error("scene and overlay command budget exceeded");
        if (overlay) result.commands.insert(result.commands.end(), overlay->begin(), overlay->end());
        validate_draw_list(result, limits.render);
        RasterCacheCandidate(cache, 0).publish();
        return result;
    };
    if ((!attachments || attachments->empty()) && std::none_of(graph.entries.begin(), graph.entries.end(),
                     [](const auto& entry) { return entry.second.node().intermediate.enabled; }))
        return direct();
    AdmittedFrameTargets admitted_targets;
    auto budget = intermediate_budget(graph, limits, std::size_t(width) * height * 4,
                                       content, overlay, attachment_views, nullptr, &admitted_targets);
    std::vector<GroupPass> passes;
    AllocationCandidate allocations;
    passes.reserve(budget.targets + 1);
    passes.push_back({{width, height, clear, {}}, {0,0}, 0, 0, 1, false, {}, {}, {}, {}});
    // The common visit needs just the incoming context. Keep the extra
    // DrawQuads in matching LIFO order only for interleaved content, not
    // in every queued layer and group. Stage styles before children as usual.
    std::vector<PassVisit> pending;
    std::vector<DrawQuad> local_commands;
    pending.reserve(graph.entries.size());
    std::size_t commands = 0;
    const auto append = [&](std::size_t pass, DrawQuad quad) {
        if (commands == limits.render.max_commands)
            throw std::length_error("intermediate aggregate command budget exceeded");
        ++commands;
        passes[pass].draw.commands.push_back(std::move(quad));
    };
    const auto append_local = [&](std::size_t pass, DrawQuad quad, const Visit& state) {
        const auto origin = passes[pass].origin;
        quad.transform = compose_affine(state.transform, quad.transform);
        if (passes[pass].automatic_extent) {
            for (auto* component : {&quad.transform.a,&quad.transform.b,&quad.transform.c,
                                    &quad.transform.d,&quad.transform.tx,&quad.transform.ty}) {
                const auto rounded = envelope_float(*component);
                *component = std::abs(rounded) < 0x1p-23f ? 0.0 : double(rounded);
            }
        }
        quad.tint = {quad.tint.r*state.tint.r, quad.tint.g*state.tint.g,
                     quad.tint.b*state.tint.b, quad.tint.a*state.tint.a};
        if (state.clip) quad.clip = quad.clip ? intersect_pixels(*quad.clip, *state.clip) : state.clip;
        if (quad.clip) {
            if (!translation_only(passes[pass].frame_transform))
                throw std::logic_error("frame-coordinate clip in an affine intermediate pass is unsupported");
            quad.clip = relative_clip(*quad.clip, origin);
        }
        append(pass, std::move(quad));
    };
    const auto enqueue_content = [&](SceneNodeId id,const Visit& state,std::size_t pass,
                                     const Graph* source,const SceneContent* local_content,
                                     const std::shared_ptr<const LayerShaderDrawBinding>& shader) {
        const std::vector<DrawQuad>* quads=nullptr;
        if (id == scene_root) quads=overlay;
        else if (local_content) {
            const auto found=local_content->find(id);
            if (found != local_content->end()) quads=&found->second;
        }
        const auto count=quads ? quads->size() : 0;
        std::vector<const SceneAttachment*> ordered;
        if (attachments && source == &graph) {
            const auto found=attachments->find(id);
            if (found != attachments->end()) {
                if (shader && !found->second.empty())
                    throw std::logic_error("attachment under an uncomposited shader is unsupported");
                for (const auto& attachment : found->second) ordered.push_back(&attachment);
                std::stable_sort(ordered.begin(),ordered.end(),[](const auto* a,const auto* b) {
                    return a->command_index < b->command_index;
                });
            }
        }
        auto cursor=ordered.size();
        for (std::size_t index=count+1;index-- > 0;) {
            if (index < count) {
                auto quad=(*quads)[index];
                if (id != scene_root) {
                    const auto& owner = require(*source, id).node();
                    if (!owner.intermediate.enabled) apply_content_style(quad, owner);
                }
                if (shader) {
                    if (quad.shader) throw std::logic_error("nested content shader composition is unsupported");
                    quad.shader=shader;
                }
                local_commands.push_back(std::move(quad));
                pending.push_back({state,pass,source,local_content,true});
            }
            while (cursor && ordered[cursor-1]->command_index == index) {
                const auto& attachment=*ordered[--cursor];
                auto context=state;
                context.transform=compose_affine(state.transform,attachment.transform);
                context.tint={state.tint.r*attachment.tint.r,state.tint.g*attachment.tint.g,
                              state.tint.b*attachment.tint.b,state.tint.a*attachment.tint.a};
                if (attachment.clip) {
                    auto clip=parent_clip_to_frame(*attachment.clip,
                        compose_affine(passes[pass].frame_transform,state.transform));
                    context.clip=context.clip ? intersect_pixels(*context.clip,clip) : std::optional<PixelRect>(clip);
                }
                if (context.depth == std::numeric_limits<std::size_t>::max())
                    throw std::length_error("attachment depth overflow");
                ++context.depth;
                const auto* attached=attachment_views->at(&attachment);
                const auto roots=attachment.subtree_root == scene_root
                    ? ordered_children(*attached,scene_root) : ChildOrder(std::vector<SceneNodeId>{attachment.subtree_root});
                for (auto it=roots.rbegin();it!=roots.rend();++it) {
                    context.id=*it;
                    pending.push_back({context,pass,attached,attachment.content.get(),{}});
                }
            }
        }
        if (cursor) throw std::invalid_argument("attachment command index exceeds content");
    };
    enqueue_content(scene_root,{scene_root,{}, {}, {}, true,0},0,&graph,nullptr,{});
    const auto roots = ordered_children(graph, scene_root);
    for (auto it = roots.rbegin(); it != roots.rend(); ++it)
        pending.push_back({{*it, {}, {}, {}, true, 1}, 0,&graph,content,{}});
    while (!pending.empty()) {
        auto visit = std::move(pending.back()); pending.pop_back();
        auto& state = visit.state;
        if (visit.is_command) {
            append_local(visit.pass, std::move(local_commands.back()), state);
            local_commands.pop_back();
            continue;
        }
        if (state.depth > limits.max_depth) throw std::length_error("scene attachment traversal depth budget exceeded");
        const auto& entry = require(*visit.graph, state.id);
        const auto& node = entry.node();
        state.transform = compose_affine(state.transform, node.properties.transform);
        if (!preflight && state.visible && node.properties.transform_active && node.matrix_cache)
            node.matrix_cache->update(state.transform);
        state.visible = state.visible && node.properties.visible && node.properties.transform_active;
        if (!state.visible) continue;
        auto* isolated = preflight && visit.graph == &graph ? preflight->isolated : nullptr;
        state.tint = modulate(state.tint, node.properties);
        if (node.properties.clip)
            state.clip = state.clip ? intersect_pixels(*state.clip, *node.properties.clip) : node.properties.clip;
        if (node.intermediate.enabled) {
            const auto* admitted = admitted_targets.find(*visit.graph, visit.content, state.id);
            const auto extent = admitted ? admitted->extent
                : intermediate_extent(*visit.graph, state.id, limits, visit.content);
            const auto allocated = admitted ? admitted->allocation : intermediate_allocation(node, extent);
            // Rev3294 DisplayChildren returns before binding or drawing
            // children when both Surface Init attempts fail for this size.
            if (!allocated.width || !allocated.height) continue;
            std::shared_ptr<SceneIntermediateAllocationState> isolated_allocation;
            const auto& allocation = isolated
                ? (isolated_allocation = PreflightOwners::isolate(isolated->allocations, node.intermediate_allocation))
                : node.intermediate_allocation;
            allocations.add(allocation, allocated, node.intermediate.raw_format);
            std::optional<PixelRect> source;
            std::optional<FloatRect> source_rectangle;
            double composite_width=extent.automatic ? allocated.width : extent.width;
            double composite_height=extent.automatic ? allocated.height : extent.height;
            const auto float_clip=node.intermediate.local_rectangle;
            if (float_clip && float_clip->width>0 && float_clip->height>0) {
                auto actual=node.intermediate.mask
                    ? intersect_rectangles(*float_clip,{0,0,double(extent.width),double(extent.height)})
                    : FloatRect{0,0,float_clip->width,float_clip->height};
                if (!actual.width || !actual.height) actual={0,0,0,0};
                source_rectangle=actual;
                composite_width=actual.width; composite_height=actual.height;
            }
            else if (node.intermediate.mask && node.intermediate.local_extent
                && node.intermediate.local_extent->width > 0 && node.intermediate.local_extent->height > 0) {
                // Mask target dimensions take priority. The original foreground
                // crop still supplies the shared image/mask UVs at composition.
                auto clipped=intersect_pixels(*node.intermediate.local_extent,{0,0,int(extent.width),int(extent.height)});
                if (!clipped.width || !clipped.height) clipped={0,0,0,0};
                source=clipped;
                composite_width=unsigned(clipped.width); composite_height=unsigned(clipped.height);
            } else if (!extent.automatic) {
                // An explicit request remains the visible crop even when an
                // unmasked target retains a larger previous allocation.
                source=PixelRect{0,0,int(extent.width),int(extent.height)};
            }
            // Map an offscreen texel to where its final composite is drawn.
            // Explicit clip offsets stay inside the child pass; a final crop
            // shifts source texels back to the composite's local zero.
            const auto frame_transform=compose_affine(passes[visit.pass].frame_transform,
                compose_affine(state.transform,{1,0,0,1,
                    (extent.automatic ? extent.x : 0)-(source_rectangle ? source_rectangle->x : source ? source->x : 0),
                    (extent.automatic ? extent.y : 0)-(source_rectangle ? source_rectangle->y : source ? source->y : 0)}));
            const PassOrigin origin{frame_transform.tx,frame_transform.ty};
            DrawQuad composite;
            composite.bounds = {extent.automatic ? extent.x : 0,extent.automatic ? extent.y : 0,
                                double(composite_width), double(composite_height)};
            composite.transform=state.transform;
            composite.tint = state.tint;
            composite.shader = node.shader;
            composite.style = node.style;
            const auto final_mask = (node.intermediate.mask && !node.intermediate.mask->extent_only) ? node.intermediate.mask : nullptr;
            if (final_mask) {
                composite.ordinary_mask_transition = isolated && visit.pass != 0
                    ? PreflightOwners::isolate(isolated->masks, node.ordinary_mask_transition)
                    : node.ordinary_mask_transition;
            }
            composite.surface_format = node.intermediate.raw_format;
            if (state.clip) {
                if (!translation_only(passes[visit.pass].frame_transform))
                    throw std::logic_error("frame-coordinate clip in an affine intermediate pass is unsupported");
                composite.clip = relative_clip(*state.clip, passes[visit.pass].origin);
            }
            const auto index = passes[visit.pass].draw.commands.size();
            append(visit.pass, std::move(composite));
            passes.push_back({{allocated.width,allocated.height,{0,0,0,0},{}},
                              origin, visit.pass, index, node.intermediate.raw_format,extent.automatic,
                              final_mask,source,frame_transform,source_rectangle});
            visit.pass = passes.size() - 1;
            passes.back().output_owner = allocation;
            // The incoming group alpha/tint and frame clip belong to its one
            // final composite. Child-local values still apply within the pass.
            state.tint = {};
            state.clip.reset();
            state.transform={1,0,0,1,-extent.x,-extent.y};
        } else if (node.kind != SceneNodeKind::group && node.kind != SceneNodeKind::emote_pending) {
            DrawQuad quad;
            capture_source(quad,node);
            quad.ordinary_mask = node.ordinary_mask;
            quad.ordinary_mask_transition = node.ordinary_mask_transition;
            quad.bounds = node.bounds;
            quad.source = node.source;
            quad.source_rectangle = node.source_rectangle;
            quad.sampling = node.sampling;
            quad.shader = node.shader;
            quad.style = node.style;
            quad.surface_format = node.surface_format;
            if (isolated && visit.pass != 0) {
                quad.ordinary_cache = PreflightOwners::isolate(isolated->layers, quad.ordinary_cache);
                quad.ordinary_mask_transition = PreflightOwners::isolate(isolated->masks, quad.ordinary_mask_transition);
            }
            append_local(visit.pass, std::move(quad), state);
        }
        if (!entry.children.empty()) {
            const auto children = ordered_child_ids(*visit.graph, entry.children.read());
            if (state.depth == std::numeric_limits<std::size_t>::max())
                throw std::length_error("scene child depth overflow");
            for (auto it = children.rbegin(); it != children.rend(); ++it)
                pending.push_back({{*it,state.transform,state.tint,state.clip,true,state.depth+1},visit.pass,
                                   visit.graph,visit.content,false});
        }
        enqueue_content(state.id,state,visit.pass,visit.graph,visit.content,
                        node.intermediate.enabled ? nullptr : node.shader);
    }
    // Prepare and validate every pass before executing any raster work. Passes
    // are in preorder, so reverse execution resolves all child dependencies.
    validate_draw_list(passes.front().draw, limits.render);
    const auto validate_pass = [&](const DrawList& draw, unsigned format) {
        if (renderer) renderer->validate_intermediate(draw, format, limits.render);
        else validate_intermediate_pass(draw, limits.render);
    };
    const auto raster_pass = [&](const DrawList& draw, unsigned format) {
        return renderer ? renderer->render_intermediate(draw, format, limits.render)
                        : render_intermediate(draw, format, limits.render);
    };
    for (std::size_t i = 1; i < passes.size(); ++i) validate_pass(passes[i].draw, passes[i].raw_format);
    RasterCacheCandidate candidate(cache, passes.size() - 1, renderer);
    struct ProducedSurface {
        std::shared_ptr<SceneIntermediateAllocationState> owner;
        std::shared_ptr<SurfaceSourceOwner> source;
        std::shared_ptr<const RgbaImage> image;
        // Reuse the cache's owning input key. Without optional retention the
        // resolved pass keeps its original DrawList, so no second copy is made.
        std::shared_ptr<const DrawList> retained_inputs;
        const DrawList* inputs = nullptr;
        unsigned raw_format = 0;
        bool rasterized = false;
    };
    if (passes.size()-1>limits.max_intermediate_groups
        || passes.size()-1>std::numeric_limits<std::size_t>::max()/sizeof(ProducedSurface))
        throw std::length_error("intermediate shared output metadata exceeds its group bound");
    std::map<SceneIntermediateAllocationState*, ProducedSurface> produced;
    std::size_t preflight_index=0;
    for (std::size_t i = passes.size(); i-- > 1;) {
        auto& pass = passes[i];
        // Child outputs have now replaced their parent placeholders. Validate
        // resolved inputs again even on a hit, preserving retained-image checks.
        validate_pass(pass.draw, pass.raw_format);
        std::shared_ptr<SurfaceSourceOwner> source;
        std::shared_ptr<const RgbaImage> image;
        if (outputs && !pass.output_owner)
            throw std::logic_error("ordinary intermediate output has no actual Group/source owner");
        const auto previous=outputs ? produced.find(pass.output_owner.get()) : produced.end();
        if (previous!=produced.end()) {
            const auto& known=previous->second;
            if (known.raw_format!=pass.raw_format || !known.inputs
                || !equivalent_draw_list(*known.inputs,pass.draw))
                throw std::logic_error("one Group output has conflicting repeated frame projections");
            // A qualified shared allocation is one actual render authority.
            // Each placement still consumes its own parent transform/mask/crop;
            // identical resolved local inputs produce one Source for this frame.
            source=known.source;image=known.image;
        } else {
            // The final mask samples the completed image on its parent quad.
            // Mask dimensions that affect the child are already in pass.draw.
            image=preflight ? prior_display_output(preflight->retained,preflight_index++,pass.draw,
                pass.raw_format,limits.render,renderer)
                : candidate.lookup(pass.draw,pass.raw_format,outputs ? &source : nullptr,outputs,pass.output_owner);
            const bool rasterized=!image;
            std::shared_ptr<const DrawList> retained_inputs;
            if (!image) {
                if (outputs) {
                    // Admit before allocation. The actual RgbaImage is mutable from
                    // creation; no const-cast, borrowed render vector or fake alias.
                    auto admitted=outputs->prepare_source_output(pass.draw.width,pass.draw.height,
                        static_cast<SurfaceSourceFormat>(pass.raw_format));
                    source=admitted.commit(raster_pass(pass.draw,pass.raw_format));
                    image=source->sample().rgba;
                } else {
                    image=seal_immutable_rgba(std::make_shared<const RgbaImage>(raster_pass(pass.draw,pass.raw_format)));
                }
                retained_inputs=candidate.rasterized(pass.draw,pass.raw_format,image,source,pass.output_owner,limits.render);
            }
            if (outputs) {
                if (!source) throw std::logic_error("ordinary intermediate output has no actual Group/source owner");
                const auto* inputs=retained_inputs ? retained_inputs.get() : &pass.draw;
                produced.emplace(pass.output_owner.get(),ProducedSurface{pass.output_owner,source,image,
                    std::move(retained_inputs),inputs,pass.raw_format,rasterized});
            }
        }
        const auto logical_bytes = target_bytes({0,0,int(image->width),int(image->height)});
        if (image->width != passes[i].draw.width || image->height != passes[i].draw.height
            || image->pixels.size() != logical_bytes)
            throw std::invalid_argument("cached intermediate output metadata is inconsistent");
        if (image->pixels.capacity() > logical_bytes) {
            const auto extra = image->pixels.capacity() - logical_bytes;
            charge_bytes(budget.target_bytes, extra, limits.max_intermediate_bytes,
                         "intermediate actual frame capacity budget exceeded");
            charge_bytes(budget.texture_bytes, extra, limits.render.max_texture_bytes,
                         "intermediate actual texture capacity budget exceeded");
        }
        auto& composite=passes[pass.parent].draw.commands[pass.composite];
        composite.image=std::move(image);
        composite.ordinary_mask=pass.final_mask;
        composite.source=pass.final_source;
        composite.source_rectangle=pass.final_source_rectangle;
    }
    auto result = std::move(passes.front().draw);
    validate_draw_list(result, limits.render);
    std::unique_ptr<ScenePreparedSurfaceOutput[]> joint;
    if (publication) {
        if (produced.size()>limits.max_nodes
            || produced.size()>std::numeric_limits<std::size_t>::max()/sizeof(ScenePreparedSurfaceOutput))
            throw std::length_error("intermediate joint output metadata exceeds its declared count bound");
        publication->admit(produced.size(),produced.size()*sizeof(ScenePreparedSurfaceOutput));
        if (!produced.empty()) joint=std::make_unique<ScenePreparedSurfaceOutput[]>(produced.size());
        std::size_t row=0;
        for (const auto& item : produced)
            joint[row++]={item.second.owner, item.first->surface, item.second.source, item.second.rasterized};
        publication->prepare(joint.get(),produced.size());
    }
    // Recheck after all fallible preparation. From the first publication on,
    // Scene output and actual consumer publication have no failure boundary.
    if (!allocations.current()) throw std::logic_error("intermediate allocation changed while preparing frame");
    if (publication && !publication->can_commit())
        throw std::logic_error("actual intermediate consumer changed while preparing frame");
    if(!preflight)allocations.publish();
    for (auto& item : produced) item.first->surface = std::move(item.second.source);
    candidate.publish();
    if (publication) publication->publish();
    return result;
}
DrawList flatten_frame(const Graph& graph, const SceneLimits& limits,
                       unsigned width, unsigned height, Color clear,
                       const SceneContent* content, const std::vector<DrawQuad>* overlay,
                       RasterCacheState* cache = nullptr,
                       const SceneAttachments* attachments = nullptr,
                       const AttachmentViews* attachment_views = nullptr,
                       SurfaceCache* outputs = nullptr,
                       SceneSurfaceOutputPublication* publication = nullptr,
                       const std::shared_ptr<SceneIntermediateRenderer>& renderer = {},
                       const PreflightCache* preflight = nullptr) {
    validate_graph(graph, limits);
    DrawList retained{width, height, clear, {}};
    if (content) for (const auto& item : *content) {
        (void)require(graph, item.first);
        if (item.second.size() > limits.render.max_commands - retained.commands.size())
            throw std::length_error("scene retained content command budget exceeded");
        retained.commands.insert(retained.commands.end(), item.second.begin(), item.second.end());
    }
    if (overlay) {
        if (overlay->size() > limits.render.max_commands - retained.commands.size())
            throw std::length_error("scene retained overlay command budget exceeded");
        retained.commands.insert(retained.commands.end(), overlay->begin(), overlay->end());
    }
    std::set<const Graph*> owners{&graph};
    std::set<std::pair<const Graph*,const SceneContent*>> contents;
    if (content) contents.emplace(&graph,content);
    std::size_t attachment_count=0;
    if (attachments) for (const auto& entry : *attachments) {
        if (entry.first != scene_root) (void)require(graph,entry.first);
        const std::vector<DrawQuad>* commands=nullptr;
        if (entry.first == scene_root) commands=overlay;
        else if (content) {
            const auto found=content->find(entry.first);
            if (found != content->end()) commands=&found->second;
        }
        if (entry.second.size() > limits.max_nodes-attachment_count)
            throw std::length_error("scene attachment count budget exceeded");
        attachment_count+=entry.second.size();
        for (const auto& attachment : entry.second) {
            if (!attachment_views || !attachment.scene || attachment.command_index > (commands ? commands->size() : 0))
                throw std::invalid_argument("invalid scene attachment owner or content boundary");
            validate_affine(attachment.transform); validate_color(attachment.tint);
            if (attachment.clip && (attachment.clip->width < 0 || attachment.clip->height < 0))
                throw std::invalid_argument("negative scene attachment clip extent");
            const auto* source=attachment_views->at(&attachment);
            if (source == &graph) throw std::invalid_argument("self-referential scene attachment");
            if (owners.insert(source).second) validate_graph(*source,limits);
            if (attachment.subtree_root != scene_root) (void)require(*source,attachment.subtree_root);
            if (attachment.content && contents.emplace(source,attachment.content.get()).second)
                for (const auto& item : *attachment.content) {
                    (void)require(*source,item.first);
                    if (item.second.size() > limits.render.max_commands-retained.commands.size())
                        throw std::length_error("scene attachment retained content budget exceeded");
                    retained.commands.insert(retained.commands.end(),item.second.begin(),item.second.end());
                }
        }
    }
    if (attachment_count) for (const auto& item : graph.entries) {
        const auto& mode=item.second.node().intermediate;
        if (!mode.enabled || mode.mask || (mode.local_extent && mode.local_extent->width > 0 && mode.local_extent->height > 0)
            || (mode.local_rectangle && mode.local_rectangle->width>0 && mode.local_rectangle->height>0)) continue;
        std::vector<SceneNodeId> pending{item.first};
        while (!pending.empty()) {
            const auto id=pending.back(); pending.pop_back();
            const auto attached=attachments->find(id);
            const auto& target=require(graph,id).node();
            const bool selected_geometry=target.logical_envelope
                && (target.logical_envelope->kind==SceneLogicalEnvelopeKind::text_current_page
                    || target.logical_envelope->kind==SceneLogicalEnvelopeKind::anime_key0);
            if (attached != attachments->end() && !attached->second.empty() && !selected_geometry)
                throw std::logic_error("automatic intermediate attachment envelope is unsupported");
            const auto& children=require(graph,id).children;
            pending.insert(pending.end(),children.begin(),children.end());
        }
    }
    validate_draw_list(retained, limits.render);
    return traverse_intermediate(graph, limits, width, height, clear, content, overlay, cache,attachments,
        attachment_views,outputs,publication,renderer,preflight);
}
void validate_checkpoint_budget(std::size_t maximum_payload) {
    if (maximum_payload > Scene::maximum_checkpoint_bytes)
        throw std::invalid_argument("scene checkpoint budget exceeds project maximum");
}
void validate_checkpoint_count(std::size_t count, const SceneLimits& limits, std::size_t maximum_payload) {
    if (count > Scene::maximum_checkpoint_nodes || count > limits.max_nodes)
        throw std::length_error("scene checkpoint node budget exceeded");
    if (count > maximum_payload / sizeof(SceneCheckpointNode))
        throw std::length_error("scene checkpoint payload budget exceeded");
}
template<class Entries, class GetNode>
std::size_t checkpoint_payload(const Entries& entries, std::size_t maximum_payload, GetNode get_node) {
    // Node count was bounded before multiplication. Charge each retained image's
    // capacity once, following the existing Scene/DrawList ownership policy.
    auto bytes = entries.size() * sizeof(SceneCheckpointNode);
    std::set<const void*> images;
    std::set<const SurfaceSourceOwner*> sources;
    std::set<const OrdinaryMaskImage*> masks;
    std::set<const LayerShaderDrawBinding*> bindings;
    std::set<const LayerShaderProgram*> programs;
    std::set<const SceneLogicalEnvelope*> envelopes;
    std::set<const SceneIntermediateAllocationState*> allocations;
    std::set<const OrdinaryMaskTransitionOwner*> mask_owners;
    std::set<const OrdinaryLayerCacheOwner*> ordinary_caches;
    std::set<const LayerMatrixCache*> matrices;
    const auto charge = [&](std::size_t amount) {
        charge_bytes(bytes, amount, maximum_payload, "scene checkpoint payload budget exceeded");
    };
    const auto charge_array = [&](std::size_t count, std::size_t size) {
        if (count > (maximum_payload - bytes) / size)
            throw std::length_error("scene checkpoint array budget exceeded");
        charge(count * size);
    };
    const auto charge_image = [&](const std::shared_ptr<const RgbaImage>& image) {
        if (image && images.insert(image.get()).second) charge(image->pixels.capacity());
    };
    for (const auto& entry : entries) {
        const auto& node = get_node(entry);
        const auto name_bytes = node.properties.sibling_name.size();
        if (name_bytes > maximum_payload - bytes)
            throw std::length_error("scene checkpoint name budget exceeded");
        bytes += name_bytes;
        charge_image(node.image);
        if(node.matrix_cache && matrices.insert(node.matrix_cache.get()).second)charge(sizeof(LayerMatrixCache));
        if(node.ordinary_cache && ordinary_caches.insert(node.ordinary_cache.get()).second){
            charge(sizeof(OrdinaryLayerCacheOwner));charge_image(node.ordinary_cache->image());
            if(const auto* old=node.ordinary_cache->retained_input()){
                charge_image(old->image);
                if(old->ordinary_mask && masks.insert(old->ordinary_mask.get()).second){
                    charge(sizeof(OrdinaryMaskImage));charge(old->ordinary_mask->values.capacity());
                    charge(old->ordinary_mask->retained_source_bytes);
                    charge(old->ordinary_mask->requested_resource.capacity());charge(old->ordinary_mask->resolved_resource.capacity());
                }
            }
        }
        if (node.source_owner) {
            const auto& source=node.source_owner;
            if (images.insert(source->pixel_backing_identity()).second) charge(source->pixel_bytes());
            if (sources.insert(source.get()).second) charge(source->metadata_bytes());
        }
        if (node.logical_envelope && envelopes.insert(node.logical_envelope.get()).second) {
            charge(sizeof(SceneLogicalEnvelope));
            charge_array(node.logical_envelope->objects.capacity(),sizeof(SceneLogicalEnvelopeObject));
        }
        if (node.intermediate_allocation && allocations.insert(node.intermediate_allocation.get()).second) {
            charge(sizeof(SceneIntermediateAllocationState));
            const auto& source = node.intermediate_allocation->surface;
            if (source) {
                if (images.insert(source->pixel_backing_identity()).second) charge(source->pixel_bytes());
                if (sources.insert(source.get()).second) charge(source->metadata_bytes());
            }
        }
        if (node.ordinary_mask_transition && mask_owners.insert(node.ordinary_mask_transition.get()).second) {
            charge(sizeof(OrdinaryMaskTransitionOwner));
            const auto source=node.ordinary_mask_transition->derived_surface();
            if (source) {
                if (images.insert(source->pixel_backing_identity()).second) charge(source->pixel_bytes());
                if (sources.insert(source.get()).second) charge(source->metadata_bytes());
            }
        }
        for (const auto& mask : {node.ordinary_mask,node.intermediate.mask})
            if (mask && masks.insert(mask.get()).second) {
                charge(sizeof(OrdinaryMaskImage));
                charge(mask->values.capacity());
                charge(mask->retained_source_bytes);
                charge(mask->requested_resource.capacity());
                charge(mask->resolved_resource.capacity());
            }
        const auto& binding = node.shader;
        if (binding && bindings.insert(binding.get()).second) {
            validate_layer_shader_draw_binding(*binding);
            charge(sizeof(LayerShaderDrawBinding));
            charge_array(binding->constants.capacity(), sizeof(LayerShaderConstant));
            charge_array(binding->textures.capacity(), sizeof(LayerShaderTexture));
            if (programs.insert(binding->program.get()).second) {
                const auto& source = binding->program->source;
                charge(sizeof(LayerShaderProgram));
                charge(source.id.capacity());
                charge(source.resource.capacity());
                charge(source.fragment.capacity());
            }
            for (const auto& constant : binding->constants) {
                charge(constant.name.capacity());
                charge_array(constant.values.capacity(), sizeof(float));
            }
            for (const auto& texture : binding->textures) {
                charge(texture.name.capacity());
                charge(texture.resource.capacity());
                charge_image(texture.image);
            }
        }
    }
    return bytes;
}
std::size_t checkpoint_payload(const SceneCheckpoint& checkpoint, std::size_t maximum_payload) {
    return checkpoint_payload(checkpoint.nodes, maximum_payload,
        [](const SceneCheckpointNode& entry) -> const SceneNode& { return entry.node; });
}
void validate_checkpoint_tree(const Graph& graph) {
    // Parents generate exactly one incoming edge per node. Any nodes unreachable
    // from roots therefore belong to a cycle; traversal never enters that cycle.
    auto pending = graph.roots;
    std::size_t visited = 0;
    while (!pending.empty()) {
        const auto id = pending.back();
        pending.pop_back();
        ++visited;
        const auto& children = graph.entries.at(id).children;
        pending.insert(pending.end(), children.begin(), children.end());
    }
    if (visited != graph.entries.size())
        throw std::invalid_argument("cyclic scene checkpoint hierarchy");
}
void prepare_node_allocation_owners(SceneNode& node) {
    if (node.kind==SceneNodeKind::group && !node.intermediate_allocation)
        node.intermediate_allocation=std::make_shared<SceneIntermediateAllocationState>();
    if(!node.matrix_cache)node.matrix_cache=std::make_shared<LayerMatrixCache>();
    if(node.kind==SceneNodeKind::image && !node.ordinary_cache)
        node.ordinary_cache=std::make_shared<OrdinaryLayerCacheOwner>();
    if ((node.ordinary_mask || node.intermediate.mask) && !node.ordinary_mask_transition)
        node.ordinary_mask_transition=std::make_shared<OrdinaryMaskTransitionOwner>();
}
void prepare_allocation_owners(Graph& graph) {
    const auto topology=graph.entries.validation_order;
    for (const auto& item : graph.entries) {
        const auto& existing=item.second.node();
        if ((existing.kind!=SceneNodeKind::group || existing.intermediate_allocation)
            && existing.matrix_cache && (existing.kind!=SceneNodeKind::image || existing.ordinary_cache)
            && (!(existing.ordinary_mask || existing.intermediate.mask) || existing.ordinary_mask_transition)) continue;
        prepare_node_allocation_owners(graph.entries.edit(item.first).edit_node());
    }
    // This pass only fills resource-owner cells. Preserve the admitted
    // relationships; edit() still discards the affected scalar/resource memos.
    graph.entries.validation_order=topology;
}
void copy_allocation_owners(Graph& graph,SceneRenderStateCopy policy,
        const std::function<bool(SceneNodeId)>* unchanged = nullptr) {
    if (policy!=SceneRenderStateCopy::independent && policy!=SceneRenderStateCopy::shared
        && policy!=SceneRenderStateCopy::reset && policy!=SceneRenderStateCopy::isolated_targets)
        throw std::invalid_argument("unknown scene render-state copy policy");
    const auto topology=graph.entries.validation_order;
    std::map<const SceneIntermediateAllocationState*,std::shared_ptr<SceneIntermediateAllocationState>> copies;
    std::map<const OrdinaryMaskTransitionOwner*,std::shared_ptr<OrdinaryMaskTransitionOwner>> mask_copies;
    std::map<const OrdinaryLayerCacheOwner*,std::shared_ptr<OrdinaryLayerCacheOwner>> cache_copies;
    std::map<const LayerMatrixCache*,std::shared_ptr<LayerMatrixCache>> matrix_copies;
    for (const auto& item : graph.entries) {
        const auto& existing=item.second.node();
        if (policy == SceneRenderStateCopy::shared || policy == SceneRenderStateCopy::isolated_targets) {
            if (existing.kind != SceneNodeKind::group) continue;
            // Only this replacement and the superseded source own the
            // descriptor. A retained surface, external property, alias or
            // materialized output continues to receive an isolated target.
            if (unchanged && item.second.exclusive_cold_copy() && (*unchanged)(item.first)) continue;
            const auto& source = existing.intermediate_allocation;
            if (!source) {
                graph.entries.set_group_allocation(item.first, std::make_shared<SceneIntermediateAllocationState>());
            } else if (policy == SceneRenderStateCopy::isolated_targets) {
                const auto found = copies.find(source.get());
                if (found != copies.end()) {
                    graph.entries.set_group_allocation(item.first,found->second);
                } else if (source.use_count() == 1) {
                    // No previous or remaining group descriptor references it.
                    auto owned = std::make_shared<SceneIntermediateAllocationState>(*source);
                    graph.entries.set_group_allocation(item.first,std::move(owned));
                } else {
                    auto owned = std::make_shared<SceneIntermediateAllocationState>(*source);
                    copies.emplace(source.get(),owned);
                    graph.entries.set_group_allocation(item.first,std::move(owned));
                }
            }
            continue;
        }
        auto& node=graph.entries.edit(item.first).edit_node();
        if(node.matrix_cache){
            auto& held=matrix_copies[node.matrix_cache.get()];
            if(!held)held=policy==SceneRenderStateCopy::reset ? std::make_shared<LayerMatrixCache>()
                : std::make_shared<LayerMatrixCache>(node.matrix_cache->read());
            node.matrix_cache=held;
        }
        if(node.ordinary_cache){
            auto& held=cache_copies[node.ordinary_cache.get()];
            if(!held)held=policy==SceneRenderStateCopy::reset ? std::make_shared<OrdinaryLayerCacheOwner>()
                : std::make_shared<OrdinaryLayerCacheOwner>(*node.ordinary_cache);
            node.ordinary_cache=held;
        }
        if (node.ordinary_mask_transition) {
            auto& owned=mask_copies[node.ordinary_mask_transition.get()];
            if (!owned) owned=policy==SceneRenderStateCopy::reset
                ? std::make_shared<OrdinaryMaskTransitionOwner>()
                : std::make_shared<OrdinaryMaskTransitionOwner>(*node.ordinary_mask_transition);
            node.ordinary_mask_transition=owned;
        }
        if (node.kind!=SceneNodeKind::group) continue;
        const auto source=node.intermediate_allocation;
        if (source && policy == SceneRenderStateCopy::independent) {
            auto& owned=copies[source.get()];
            if (!owned) owned=std::make_shared<SceneIntermediateAllocationState>(*source);
            node.intermediate_allocation=owned;
        } else node.intermediate_allocation=std::make_shared<SceneIntermediateAllocationState>();
    }
    // Owner isolation changes neither dense indices, parents nor ordering.
    // Reuse that proof only; validation below rechecks all cloned/live cells.
    graph.entries.validation_order=topology;
}
using AllocationVersions=std::vector<std::pair<std::shared_ptr<SceneIntermediateAllocationState>,std::uint64_t>>;
template<class GraphView>
AllocationVersions allocation_versions(const GraphView& graph) {
    AllocationVersions result;
    detail::BorrowedPointerSet owners;
    for (const auto& item : graph.entries) {
        const auto& owner=item.second.node().intermediate_allocation;
        if (owner && owners.insert(owner.get())) result.emplace_back(owner,owner->revision);
    }
    return result;
}
bool allocation_versions_current(const AllocationVersions& versions) noexcept {
    for (const auto& item : versions) if (item.first->revision!=item.second) return false;
    return true;
}
using AllocationResets=std::vector<std::pair<std::shared_ptr<SceneIntermediateAllocationState>,unsigned>>;
template<class GraphView>
AllocationResets allocation_resets(const Graph& before,const GraphView& after,
                                   const SceneNodeId* only_changed = nullptr) {
    AllocationResets result;
    std::map<SceneIntermediateAllocationState*,unsigned> owners;
    for (const auto& item : after.entries) {
        const auto& node=item.second.node();
        const auto& owner=node.intermediate_allocation;
        if (!owner) continue;
        bool disabled=false;
        if (!node.intermediate.enabled && (!only_changed || *only_changed==item.first)) {
            const auto old=before.entries.find(item.first);
            disabled=old!=before.entries.end() && old->second.node().intermediate_allocation==owner
                && old->second.node().intermediate.enabled;
        }
        if (!disabled && owner->raw_format==node.intermediate.raw_format) continue;
        if (owner->revision==std::numeric_limits<std::uint64_t>::max())
            throw std::length_error("intermediate allocation reset revision exhausted");
        const auto found=owners.emplace(owner.get(),node.intermediate.raw_format);
        if (!found.second && found.first->second!=node.intermediate.raw_format)
            throw std::logic_error("conflicting formats for one scene allocation identity");
        if (found.second) result.emplace_back(owner,node.intermediate.raw_format);
    }
    return result;
}
SceneNode prepare_node_update(const SceneNode& previous,SceneNode node,bool emote_frame = false) {
    if (!node.ordinary_mask_transition) node.ordinary_mask_transition=previous.ordinary_mask_transition;
    if(!node.matrix_cache)node.matrix_cache=previous.matrix_cache;
    if(node.kind!=SceneNodeKind::image)node.ordinary_cache.reset();
    else if(!emote_frame && (node.image!=previous.image || node.source_owner!=previous.source_owner))
        node.ordinary_cache=std::make_shared<OrdinaryLayerCacheOwner>();
    else if(!node.ordinary_cache)node.ordinary_cache=previous.ordinary_cache;
    node.intermediate_allocation=node.kind==SceneNodeKind::group
        ? (previous.kind==SceneNodeKind::group ? previous.intermediate_allocation : nullptr) : nullptr;
    validate_node(node);
    return node;
}
void publish_allocation_resets(const AllocationResets& resets) noexcept {
    for (const auto& item : resets) {
        auto& owner=*item.first;
        owner.width=owner.height=0; owner.raw_format=item.second;
        owner.surface.reset(); ++owner.revision;
    }
}
}

struct SceneRasterCache::Impl : RasterCacheState {
    explicit Impl(SceneRasterCacheLimits requested) {
        if (!requested.max_entries || !requested.max_pixel_bytes || !requested.max_metadata_bytes)
            throw std::invalid_argument("raster cache limits must be positive");
        limits = requested;
    }
};
void validate_scene_node(const SceneNode& node) { validate_node(node); }
SceneRasterCache::SceneRasterCache(SceneRasterCacheLimits limits) : impl_(std::make_unique<Impl>(limits)) {}
SceneRasterCache::~SceneRasterCache() = default;
void SceneRasterCache::clear() noexcept {
    std::vector<RasterCacheEntry>().swap(impl_->entries);
    impl_->stats.entries = impl_->stats.pixel_bytes = impl_->stats.metadata_bytes = 0;
}
SceneRasterCacheStats SceneRasterCache::stats() const {
    auto result = impl_->stats;
    CacheFootprint current;
    auto reporting = impl_->limits;
    reporting.max_pixel_bytes = reporting.max_metadata_bytes = std::numeric_limits<std::size_t>::max();
    if (!cache_footprint(impl_->entries, nullptr, reporting, current))
        throw std::length_error("raster cache current source capacity accounting overflow");
    result.pixel_bytes = current.pixels; result.metadata_bytes = current.metadata;
    return result;
}

struct Scene::Impl {
    SceneLimits limits;
    Graph graph;
    std::uint64_t revision = 0;
    const std::shared_ptr<const unsigned char> owner = std::make_shared<const unsigned char>(0);
    explicit Impl(SceneLimits requested) : limits(requested) {
        if (!limits.max_nodes || !limits.max_depth || !limits.max_envelope_objects || !limits.max_envelope_bytes)
            throw std::invalid_argument("scene limits must be positive");
        if (!limits.max_intermediate_groups || !limits.max_intermediate_bytes)
            throw std::invalid_argument("intermediate limits must be positive");
        validate_graph(graph, limits);
        // Graph validation uses its own command budget; validate the frame policy too.
        validate_draw_list({1, 1, {0, 0, 0, 0}, {}}, limits.render);
    }
    enum class OwnerPreparation { fill_missing, already_owned };
    void commit(Graph& staged,std::size_t appended_root=ValidationOrder::no_parent,
                OwnerPreparation owners=OwnerPreparation::fill_missing) {
        if (revision == std::numeric_limits<std::uint64_t>::max())
            throw std::length_error("scene mutation revision exhausted");
        if (owners==OwnerPreparation::fill_missing) prepare_allocation_owners(staged);
        auto resets=allocation_resets(graph,staged);
        validate_graph(staged, limits, appended_root);
        graph.entries.swap(staged.entries);
        graph.roots.swap(staged.roots);
        std::swap(graph.next_sequence, staged.next_sequence);
        ++revision;
        publish_allocation_resets(resets);
    }
};

struct SceneEdit::Data {
    Graph graph;
    std::optional<SceneStructure> placement;
    std::shared_ptr<const unsigned char> owner;
    std::uint64_t revision = 0;
    AllocationVersions allocation_versions;
    AllocationResets allocation_resets;
};
SceneEdit::SceneEdit() = default;
SceneEdit::~SceneEdit() = default;
SceneEdit::SceneEdit(SceneEdit&&) noexcept = default;
SceneEdit& SceneEdit::operator=(SceneEdit&&) noexcept = default;

Scene::Scene(SceneLimits limits) : impl_(std::make_unique<Impl>(limits)) {}
Scene::~Scene() = default;

static std::size_t edit_tree_structure(Graph& staged, const std::vector<SceneNodeId>& remove_roots,
                                       std::vector<SceneNewNode>& create, const SceneLimits& limits);

void Scene::prepare_bank_replacement(const Scene& source,const std::function<bool(SceneNodeId)>& unchanged,
                                     std::vector<SceneNewNode> create,
                                     const std::vector<SceneNodeId>& remove_roots) {
    if (this==&source || size()!=0 || !unchanged) throw std::logic_error("bank replacement requires an unpublished destination");
    auto staged=source.impl_->graph;
    copy_allocation_owners(staged,SceneRenderStateCopy::isolated_targets,&unchanged);
    staged.next_sequence=std::max(staged.next_sequence,impl_->graph.next_sequence);
    const auto first_appended = create.empty() && remove_roots.empty() ? ValidationOrder::no_parent
        : edit_tree_structure(staged,remove_roots,create,impl_->limits);
    // The source already owns its matrices, masks and cache cells.
    // Copying keeps or isolates group targets, and the edit owns every new cell.
    impl_->commit(staged,first_appended,Impl::OwnerPreparation::already_owned);
}
void Scene::copy_from(const Scene& source,SceneRenderStateCopy policy) {
    auto staged = source.impl_->graph;
    copy_allocation_owners(staged,policy);
    staged.next_sequence = std::max(staged.next_sequence, impl_->graph.next_sequence);
    impl_->commit(staged);
}
struct SceneOutputOwnerEdit::Data {
    struct Transfer {
        SceneNodeId id;
        const SceneIntermediateAllocationState* previous;
        const SceneIntermediateAllocationState* replacement;
        std::uint64_t previous_revision, replacement_revision;
        SceneIntermediateAllocationState replacement_state;
    };
    std::shared_ptr<const unsigned char> previous_scene, replacement_scene;
    std::uint64_t previous_revision, replacement_revision;
    std::vector<Transfer> transfers;
};
SceneOutputOwnerEdit::SceneOutputOwnerEdit() = default;
SceneOutputOwnerEdit::~SceneOutputOwnerEdit() = default;
SceneOutputOwnerEdit::SceneOutputOwnerEdit(SceneOutputOwnerEdit&&) noexcept = default;
SceneOutputOwnerEdit& SceneOutputOwnerEdit::operator=(SceneOutputOwnerEdit&&) noexcept = default;

static bool same_intermediate_request(const SceneIntermediateRender& a,
                                      const SceneIntermediateRender& b) noexcept {
    const auto same_rect = [](const auto& x, const auto& y) {
        return bool(x)==bool(y) && (!x || (x->x==y->x && x->y==y->y &&
                                          x->width==y->width && x->height==y->height));
    };
    return a.enabled && b.enabled && a.raw_format==b.raw_format && a.mask==b.mask &&
           same_rect(a.local_extent,b.local_extent) && same_rect(a.local_rectangle,b.local_rectangle);
}

SceneOutputOwnerEdit Scene::stage_preserve_output_owners(const Scene& retiring) {
    SceneOutputOwnerEdit edit;
    if (&retiring==this || impl_->revision==std::numeric_limits<std::uint64_t>::max() ||
        retiring.impl_->revision==std::numeric_limits<std::uint64_t>::max()) return edit;
    auto& entries=impl_->graph.entries;
    const auto& old=retiring.impl_->graph.entries;
    for (const auto& row:entries) {
        const auto& replacement=row.second.node();
        if (replacement.kind!=SceneNodeKind::group || !replacement.intermediate.enabled) continue;
        const auto before=old.find(row.first);
        if (before==old.end() || !before->second.owns_exclusive_output()) continue;
        const auto& previous=before->second.node();
        const auto& a=previous.intermediate_allocation;
        const auto& b=replacement.intermediate_allocation;
        if (!a->surface || !b || a==b || a->raw_format!=b->raw_format ||
            !same_intermediate_request(previous.intermediate,replacement.intermediate)) continue;
        if (!edit.data_) {
            edit.data_=std::make_unique<SceneOutputOwnerEdit::Data>();
            edit.data_->previous_scene=retiring.impl_->owner;
            edit.data_->replacement_scene=impl_->owner;
            edit.data_->previous_revision=retiring.impl_->revision;
            edit.data_->replacement_revision=impl_->revision;
        }
        if (edit.data_->transfers.size()>=impl_->limits.max_intermediate_groups) return {};
        edit.data_->transfers.push_back({row.first,a.get(),b.get(),a->revision,b->revision,*b});
        // A replacement may share its SceneNode with NEXT even when the
        // retired allocation is exclusive. Detach the descriptor while
        // allocation can still fail, without touching either live bank.
        entries.set_group_allocation(row.first,b);
    }
    return edit;
}

bool Scene::can_commit_output_owners(const Scene& retiring,const SceneOutputOwnerEdit& edit) const noexcept {
    if (!edit.data_) return true;
    const auto& data=*edit.data_;
    if (data.previous_scene!=retiring.impl_->owner || data.replacement_scene!=impl_->owner ||
        data.previous_revision!=retiring.impl_->revision || data.replacement_revision!=impl_->revision) return false;
    const auto& current=impl_->graph.entries;
    const auto& old=retiring.impl_->graph.entries;
    for (const auto& transfer:data.transfers) {
        const auto a=old.find(transfer.id), b=current.find(transfer.id);
        if (a==old.end() || b==current.end() || !a->second.owns_exclusive_output()) return false;
        const auto slot=b->second.exclusive_output_slot();
        const auto& previous=a->second.node().intermediate_allocation;
        if (!slot || !*slot || previous.get()!=transfer.previous || slot->get()!=transfer.replacement ||
            previous->revision!=transfer.previous_revision || (*slot)->revision!=transfer.replacement_revision) return false;
    }
    return true;
}

bool Scene::commit_preserve_output_owners(Scene& retiring,SceneOutputOwnerEdit&& edit) noexcept {
    if (!edit.data_) return true;
    if (!can_commit_output_owners(retiring,edit)) return false;
    static_assert(std::is_nothrow_swappable<SceneIntermediateAllocationState>::value,
                  "output transfer must move state without allocation");
    for (auto& transfer:edit.data_->transfers) {
        const auto a=retiring.impl_->graph.entries.find(transfer.id)->second.exclusive_output_slot();
        const auto b=impl_->graph.entries.find(transfer.id)->second.exclusive_output_slot();
        // Hold the old state in the transaction until after the whole flip.
        std::swap(**a,transfer.replacement_state);
        a->swap(*b);
    }
    ++retiring.impl_->revision;
    ++impl_->revision;
    return true;
}
void Scene::swap(Scene& other) noexcept {
    impl_.swap(other.impl_);
}
struct SceneRollback::Data {
    Scene graph;
    std::shared_ptr<const unsigned char> owner;
    std::uint64_t revision = 0;
    std::map<std::shared_ptr<SceneIntermediateAllocationState>, SceneIntermediateAllocationState> allocations;
    std::map<std::shared_ptr<LayerMatrixCache>, LayerMatrixCache> matrices;
    std::map<std::shared_ptr<OrdinaryLayerCacheOwner>, OrdinaryLayerCacheOwner> caches;
    std::map<std::shared_ptr<OrdinaryMaskTransitionOwner>, OrdinaryMaskTransitionOwner> masks;
    explicit Data(SceneLimits limits) : graph(limits) {}
};
SceneRollback::SceneRollback() = default;
SceneRollback::~SceneRollback() = default;
SceneRollback::SceneRollback(SceneRollback&&) noexcept = default;
SceneRollback& SceneRollback::operator=(SceneRollback&&) noexcept = default;
std::size_t SceneRollback::metadata_bytes() const {
    if (!data_) return 0;
    return data_->graph.declared_graph_storage_bytes() + sizeof(Data)
        + data_->allocations.size() * (sizeof(decltype(data_->allocations)::value_type) + 4 * sizeof(void*))
        + data_->matrices.size() * (sizeof(decltype(data_->matrices)::value_type) + 4 * sizeof(void*))
        + data_->caches.size() * (sizeof(decltype(data_->caches)::value_type) + 4 * sizeof(void*))
        + data_->masks.size() * (sizeof(decltype(data_->masks)::value_type) + 4 * sizeof(void*));
}
SceneRollback Scene::stage_rollback() const {
    SceneRollback state;
    state.data_ = std::make_unique<SceneRollback::Data>(impl_->limits);
    auto& saved = *state.data_;
    saved.owner = impl_->owner;
    saved.revision = impl_->revision;
    saved.graph.impl_->graph = impl_->graph;
    for (const auto& entry : impl_->graph.entries) {
        const auto& node = entry.second.node();
        if (node.intermediate_allocation) saved.allocations.try_emplace(node.intermediate_allocation, *node.intermediate_allocation);
        if (node.matrix_cache) saved.matrices.try_emplace(node.matrix_cache, *node.matrix_cache);
        if (node.ordinary_cache) saved.caches.try_emplace(node.ordinary_cache, *node.ordinary_cache);
        if (node.ordinary_mask_transition) saved.masks.try_emplace(node.ordinary_mask_transition, *node.ordinary_mask_transition);
    }
    return state;
}
void Scene::rollback(SceneRollback&& state) noexcept {
    if (!state.data_) std::terminate();
    auto& saved = *state.data_;
    const auto restore = [](auto& values) noexcept {
        for (auto& cell : values) std::swap(*cell.first, cell.second);
    };
    restore(saved.allocations);
    restore(saved.matrices);
    restore(saved.caches);
    restore(saved.masks);
    if (impl_->owner != saved.owner) swap(saved.graph);
    else {
        impl_->graph.entries.swap(saved.graph.impl_->graph.entries);
        impl_->graph.roots.swap(saved.graph.impl_->graph.roots);
        std::swap(impl_->graph.next_sequence, saved.graph.impl_->graph.next_sequence);
        impl_->revision = saved.revision;
    }
}
OwnedMetadataVersion Scene::owned_node_version() const noexcept {
    return {impl_->owner,impl_->revision};
}

std::size_t Scene::declared_graph_storage_bytes() const {
    const auto& graph=impl_->graph;
    std::size_t total=sizeof(Impl);
    const auto charge=[&](std::size_t bytes) {
        if (bytes>std::numeric_limits<std::size_t>::max()-total)
            throw std::length_error("Scene declared graph storage overflow");
        total+=bytes;
    };
    const auto array=[&](std::size_t n,std::size_t width) {
        if (n>std::numeric_limits<std::size_t>::max()/width)
            throw std::length_error("Scene declared graph array overflow");
        charge(n*width);
    };
    array(graph.entries.value_capacity(),sizeof(decltype(graph.entries)::value_type));
    array(graph.entries.key_capacity(),sizeof(SceneNodeId));
    // Charge each held descriptor and shared allocation, including when another graph also holds it.
    array(graph.entries.size(), sizeof(SceneNode) + 2 * sizeof(void*));
    // Count the validation storage even before qualification. Sharing
    // keeps graph copies cheap while each graph charges its held capacity.
    array(graph.entries.size(), sizeof(Entry::Memo) + 2 * sizeof(void*));
    // Charge the bounded receipt even before its lazy construction. Shared
    // copies may conservatively charge it twice; no admission depends on when
    // a later validation happens to materialize this pure relationship index.
    if (!graph.entries.empty()) {
        charge(sizeof(ValidationOrder));
        array(graph.entries.validation_order ? graph.entries.validation_order->visits.capacity()
            : graph.entries.size(),sizeof(ValidationOrder::Visit));
    }
    array(graph.roots.capacity(),sizeof(SceneNodeId));
    const auto bound=std::min(graph.entries.size(),maximum_checkpoint_nodes);
    detail::PointerIdentitySet<maximum_checkpoint_nodes> allocations(bound),matrices(bound);
    for (const auto& entry:graph.entries) {
        charge(entry.second.children.storage_overhead());
        array(entry.second.children.capacity(),sizeof(SceneNodeId));
        charge(entry.second.node().properties.sibling_name.capacity());
        const auto* matrix=entry.second.node().matrix_cache.get();
        bool first_matrix = false;
        try { first_matrix = matrices.insert(matrix); }
        catch (const std::length_error&) { throw std::length_error("Scene matrix catalogue exceeded its node bound"); }
        if (first_matrix) charge(sizeof(LayerMatrixCache));
        const auto* owner=entry.second.node().intermediate_allocation.get();
        bool first_owner = false;
        try { first_owner = allocations.insert(owner); }
        catch (const std::length_error&) { throw std::length_error("Scene allocation catalogue exceeded its node bound"); }
        if (first_owner) charge(sizeof(SceneIntermediateAllocationState));
    }
    return total;
}
std::optional<ScenePreparedSurfaceOutput> Scene::completed_surface_output(SceneNodeId id) const {
    const auto& node=require(impl_->graph,id).node();
    const auto owner=node.intermediate_allocation;
    if (node.kind!=SceneNodeKind::group || !node.intermediate.enabled || !owner || !owner->surface)
        return {};
    return ScenePreparedSurfaceOutput{owner,owner->surface,owner->surface};
}
void Scene::create(SceneNodeId id, SceneNode node, SceneNodeId parent_id) {
    const auto& graph = impl_->graph;
    if (id == scene_root || contains(id)) throw std::invalid_argument("zero or duplicate scene node ID");
    if (parent_id != scene_root) (void)require(graph, parent_id);
    if (graph.entries.size() == impl_->limits.max_nodes) throw std::length_error("scene node budget exceeded");
    if (graph.next_sequence == std::numeric_limits<std::uint64_t>::max())
        throw std::length_error("scene creation sequence exhausted");
    validate_node(node);
    if (node.kind==SceneNodeKind::group) node.intermediate_allocation=std::make_shared<SceneIntermediateAllocationState>();
    auto staged = graph;
    staged.entries.emplace(id, Entry{std::move(node), parent_id, staged.next_sequence++, {}});
    siblings(staged, parent_id).push_back(id);
    impl_->commit(staged);
}
void Scene::update(SceneNodeId id, SceneNode node) {
    update_node(id, std::move(node), false);
}
void Scene::publish_emote_frame(SceneNodeId id, SceneNode frame) {
    update_node(id, std::move(frame), true);
}
bool Scene::try_pending_visual_edit(SceneNodeId id, SceneNode node, PendingVisualFields fields,
                                    const std::function<void()>& publish_owners) {
    auto& entries=impl_->graph.entries;
    const auto& previous=require(impl_->graph,id);
    // Only the admitted visual fields and the selected property's cache cells can differ.
    // All resource, visibility, topology and target-allocation inputs stay owned
    // by this placement. Other edits use the full graph admission.
    auto expected=previous.node();
    const auto& from=expected.properties.transform;
    const auto& to=node.properties.transform;
    // An unexecuted identity uses +0 off-diagonals. Recomposition can
    // produce -0 even when scale and angle remain untouched. Keep the new
    // matrix bits after comparing the linear part by numeric equality.
    if (from.a!=to.a || from.b!=to.b || from.c!=to.c || from.d!=to.d) return false;
    if (fields.visibility) expected.properties.visible=node.properties.visible;
    if (fields.opacity) {
        if (!previous.children.empty() ||
            (node.kind != SceneNodeKind::image && node.kind != SceneNodeKind::solid)) return false;
        expected.properties.opacity=node.properties.opacity;
    }
    if (fields.crop) {
        if (previous.node().kind!=SceneNodeKind::image || !previous.children.empty()) return false;
        // The original requested rectangle is queryable even outside the image.
        // The independently intersected rectangle and bounds govern drawing and hit testing.
        expected.requested_source=node.requested_source;
        expected.requested_source_rectangle=node.requested_source_rectangle;
        expected.source=node.source;
        expected.source_rectangle=node.source_rectangle;
        expected.bounds=node.bounds;
    }
    expected.properties.transform=to;
    expected.matrix_cache=node.matrix_cache;
    expected.ordinary_cache=node.ordinary_cache;
    expected.ordinary_mask_transition=node.ordinary_mask_transition;
    if (!detail::same_scene_node_state(expected,node) || expected.surface_layer_use!=node.surface_layer_use
        || !node.matrix_cache || (node.kind==SceneNodeKind::image)!=bool(node.ordinary_cache)
        || ((node.ordinary_mask || node.intermediate.mask) && !node.ordinary_mask_transition)) return false;
    if (impl_->revision==std::numeric_limits<std::uint64_t>::max())
        throw std::length_error("scene mutation revision exhausted");
    // Moving a child of an offscreen pass may resize its parent's target.
    // Such a command uses the ordinary intermediate and resource budgets.
    std::vector<const SceneNode*> ancestors;
    for (auto parent=previous.parent;parent!=scene_root;) {
        const auto& entry=require(impl_->graph,parent);
        if (entry.node().intermediate.enabled) return false;
        ancestors.push_back(&entry.node());
        parent=entry.parent;
    }
    // The binding/number of render resources cannot change here. The moved
    // branch still validates its own samplers, including aliased mutable pixels.
    const auto validate_geometry=[&](const SceneNode& value,const Affine2D& world, Color tint) {
        validate_node(value);
        if (!value.image && !value.shader && !value.ordinary_mask && !value.source_owner) {
            detail::validate_transformed_bounds(world,value.bounds);
            return;
        }
        const std::optional<PixelRect> no_source;
        const std::optional<FloatRect> no_rectangle;
        const bool checked_crop=value.source_owner || value.kind==SceneNodeKind::emote_pending;
        detail::validate_borrowed_draw_list(1,1,{0,0,0,0},1,impl_->limits.render,
            [&](std::size_t)->detail::BorrowedDrawQuad {
                return {value.image.get(),world,value.bounds,checked_crop?no_source:value.source,
                    tint,value.properties.clip,value.sampling,value.shader.get(),nullptr,
                    value.source_owner?nullptr:value.ordinary_mask.get(),value.style,
                    checked_crop?no_rectangle:value.source_rectangle,value.surface_format,false,false};
            });
    };
    Affine2D world;
    Color inherited_tint;
    for (auto it=ancestors.rbegin();it!=ancestors.rend();++it) {
        world=compose_affine(world,(*it)->properties.transform);
        if (fields.opacity) inherited_tint=modulate(inherited_tint,(*it)->properties);
    }
    if (node.intermediate.enabled) return false;
    const auto incoming=world;
    world=compose_affine(world,node.properties.transform);
    const auto tint=fields.opacity ? modulate(inherited_tint,node.properties) : node.properties.tint;
    validate_geometry(node,world,tint);
    // Placement changes only inherited transforms. Stage new receipts for
    // the already validated branch, keeping unrelated branches admitted.
    // A crop or visibility edit keeps the existing leaf-only admission.
    const auto qualified = [](const Entry::Memo& memo) {
        return memo.projection_serial && memo.affine_valid && memo.node_valid && memo.quad_valid;
    };
    const auto& prior = previous.memo();
    bool retained_projection = entries.projection_admitted && qualified(prior)
        && (previous.children.empty() || (!fields.visibility && !fields.crop
            && !needs_live_projection(node)))
        && std::fegetround() == FE_TONEAREST && identical_affine(incoming, prior.incoming);
    const auto root_serial = retained_projection ? new_descriptor_serial() : 0;
    retained_projection = retained_projection && root_serial;

    struct Visit {
        SceneNodeId id;
        Affine2D incoming;
        std::uint64_t previous_parent, next_parent;
    };
    struct PreparedMemo {
        const Entry* entry;
        std::shared_ptr<Entry::Memo> receipt;
    };
    std::vector<Visit> children;
    std::vector<PreparedMemo> receipts;
    for (const auto child : previous.children)
        children.push_back({child, world, prior.projection_serial, root_serial});
    while (!children.empty()) {
        const auto visit = children.back();
        children.pop_back();
        const auto& entry = require(impl_->graph, visit.id);
        const auto& child = entry.node();
        if (child.intermediate.enabled) return false;
        if (fields.visibility && (child.logical_envelope || child.kind == SceneNodeKind::emote_pending))
            return false;
        const auto inherited = compose_affine(visit.incoming, child.properties.transform);
        validate_geometry(child, inherited, child.properties.tint);
        const auto& old = entry.memo();
        std::uint64_t serial = 0;
        const bool stable_geometry = !needs_live_projection(child)
            || (has_independent_image(child) && (!child.logical_envelope
                || detail::envelope_is_immutable(child.logical_envelope)));
        if (retained_projection && qualified(old) && old.projected_parent == visit.previous_parent && stable_geometry) {
            serial = new_descriptor_serial();
            if (serial) {
                auto next = std::make_shared<Entry::Memo>(old);
                next->incoming = visit.incoming;
                next->world = inherited;
                next->projected_parent = visit.next_parent;
                next->projection_serial = serial;
                if (child.image) {
                    next->image_width = child.image->width;
                    next->image_height = child.image->height;
                }
                receipts.push_back({&entry, std::move(next)});
            }
        }
        retained_projection = retained_projection && serial;
        for (const auto next : entry.children)
            children.push_back({next, inherited, old.projection_serial, serial});
    }

    Entry replacement{std::move(node), previous.parent, previous.sequence, previous.children};
    auto order = entries.validation_order;
    if (retained_projection) {
        auto& memo = replacement.edit_memo();
        memo = prior;
        memo.world = world;
        if (fields.opacity) memo.quad_tint = tint;
        if (const auto& image = replacement.node().image) {
            memo.image_width = image->width;
            memo.image_height = image->height;
        }
        memo.projection_serial = root_serial;
    }

    publish_owners();
    // Runtime's pure owner callback does not edit the Scene. The borrowed
    // descendants are stable through publication, which cannot allocate.
    auto& live = entries.edit(id);
    live.swap_node(replacement);
    live.take_memo(replacement);
    if (retained_projection) for (auto& item : receipts)
        item.entry->publish_memo(std::move(item.receipt));
    entries.validation_order = std::move(order);
    entries.projection_admitted = retained_projection;
    ++impl_->revision;
    return true;
}
void Scene::update_node(SceneNodeId id, SceneNode node, bool emote_frame) {
    const auto& previous=require(impl_->graph,id);
    if (emote_frame && ((previous.node().kind != SceneNodeKind::emote_pending && previous.node().kind != SceneNodeKind::image)
        || node.kind != SceneNodeKind::image || !node.source_owner || !node.ordinary_cache
        || node.ordinary_cache->image() || node.ordinary_cache == previous.node().ordinary_cache))
        throw std::invalid_argument("E-mote publication requires a new image and empty property cache");
    node=prepare_node_update(previous.node(),std::move(node),emote_frame);
    SceneEntries::value_type replacement{id,
        Entry{std::move(node),previous.parent,previous.sequence,previous.children}};
    if (impl_->revision==std::numeric_limits<std::uint64_t>::max())
        throw std::length_error("scene mutation revision exhausted");
    prepare_node_allocation_owners(replacement.second.edit_node());
    const ReplacedNodeGraph candidate(impl_->graph,replacement);
    auto resets=allocation_resets(impl_->graph,candidate,&id);
    validate_graph(candidate,impl_->limits);

    // Complete admission precedes this nonthrowing publication. Unchanged
    // nodes/resources never acquire candidate copies or replacement owners.
    // Validation may refresh their pure scalar memos, which carry no resource
    // admission and are requalified against inherited values on the next call.
    auto& live=impl_->graph.entries.edit(id);
    live.swap_node(replacement.second);
    live.take_memo(replacement.second);
    impl_->graph.entries.validation_order=candidate.entries.validation_order;
    impl_->graph.entries.projection_admitted=candidate.entries.projection_admitted;
    ++impl_->revision;
    publish_allocation_resets(resets);
}
void Scene::assign_surface(SceneNodeId id, SceneNode replacement) {
    if (require(impl_->graph,id).node().kind == SceneNodeKind::group || replacement.kind == SceneNodeKind::group)
        throw std::invalid_argument("surface assignment requires an ordinary leaf");
    replacement.ordinary_mask.reset();
    replacement.ordinary_mask_transition=std::make_shared<OrdinaryMaskTransitionOwner>();
    replacement.ordinary_cache=std::make_shared<OrdinaryLayerCacheOwner>();
    update(id,std::move(replacement));
}
bool Scene::set_ordinary_mask(SceneNodeId id, std::shared_ptr<const OrdinaryMaskImage> mask) {
    auto replacement=node(id);
    if (mask) validate_ordinary_mask_image(*mask,impl_->limits.render);
    if (replacement.kind == SceneNodeKind::group) replacement.intermediate.mask=std::move(mask);
    else {
        if (mask && !leaf_mask_fits(replacement,*mask)) return false;
        replacement.ordinary_mask=std::move(mask);
    }
    update(id,std::move(replacement));
    return true;
}
void Scene::set_properties(SceneNodeId id, SceneProperties properties) {
    auto updated = node(id);
    updated.properties = std::move(properties);
    update(id, std::move(updated));
}
void Scene::set_intermediate_render(SceneNodeId id, SceneIntermediateRender state) {
    auto updated = node(id);
    updated.intermediate = std::move(state);
    update(id, std::move(updated));
}
void Scene::reparent(SceneNodeId id, SceneNodeId parent_id) {
    const auto& graph = impl_->graph;
    const auto& entry = require(graph, id);
    if (parent_id != scene_root) (void)require(graph, parent_id);
    for (auto ancestor = parent_id; ancestor != scene_root; ancestor = require(graph, ancestor).parent)
        if (ancestor == id) throw std::invalid_argument("scene reparent would create a cycle");
    if (entry.parent == parent_id) return;
    auto staged = graph;
    detach(staged, id);
    staged.entries.edit(id).parent = parent_id;
    siblings(staged, parent_id).push_back(id);
    impl_->commit(staged);
}
void Scene::remove(SceneNodeId id) {
    (void)require(impl_->graph, id);
    auto staged = impl_->graph;
    detach(staged, id);
    std::vector<SceneNodeId> pending{id};
    while (!pending.empty()) {
        const auto current = pending.back();
        pending.pop_back();
        const auto& entry = staged.entries.at(current);
        pending.insert(pending.end(), entry.children.begin(), entry.children.end());
        staged.entries.erase(current);
    }
    impl_->commit(staged);
}
void Scene::clear() noexcept {
    impl_->graph.entries.clear();
    impl_->graph.roots.clear();
    if (impl_->revision != std::numeric_limits<std::uint64_t>::max()) ++impl_->revision;
}
SceneEdit Scene::stage_updates(const std::vector<SceneNodeUpdate>& updates) const {
    if (impl_->revision==std::numeric_limits<std::uint64_t>::max())
        throw std::length_error("scene mutation revision exhausted");
    if (updates.size()>impl_->limits.max_nodes || updates.capacity()>impl_->limits.max_nodes)
        throw std::length_error("scene update metadata exceeds its node bound");
    std::set<SceneNodeId> identities;
    for (const auto& update:updates) {
        (void)require(impl_->graph,update.id);
        if (!identities.insert(update.id).second)
            throw std::invalid_argument("duplicate staged scene update identity");
    }
    SceneEdit result;
    result.data_=std::make_unique<SceneEdit::Data>();
    auto& staged=result.data_->graph;
    staged=impl_->graph;
    for (const auto& update:updates)
        staged.entries.replace_node(update.id, prepare_node_update(staged.entries.at(update.id).node(), update.node));
    // This is one atomic internal projection. Prefix resource/geometry states
    // are not published or admitted separately; every final budget still runs.
    prepare_allocation_owners(staged);
    result.data_->allocation_resets=allocation_resets(impl_->graph,staged);
    validate_graph(staged,impl_->limits);
    result.data_->allocation_versions=allocation_versions(staged);
    result.data_->owner=impl_->owner;
    result.data_->revision=impl_->revision;
    return result;
}
// Removing one leaf changes dense indices, but never a retained parent,
// depth or sibling relationship. No allocation or resource proof is reused.
static void erase_leaf_visit(ValidationOrder& order, std::size_t removed) {
    std::size_t kept = 0;
    for (auto visit : order.visits) {
        if (visit.index == removed) continue;
        if (visit.index > removed) --visit.index;
        if (visit.parent != ValidationOrder::no_parent && visit.parent > removed) --visit.parent;
        order.visits[kept++] = visit;
    }
    order.visits.resize(kept);
}

// Auto-created path ancestors and their leaf form a single new subtree. Its
// first node is the only new sibling of any retained node; dense indices of
// all retained nodes stay fixed after any retired leaf is accounted for.
template<class GraphView>
static bool append_path_visits(GraphView& graph, const std::vector<SceneNewNode>& path,
                               const ValidationOrder& prior, const SceneLimits& limits) {
    const auto index = graph.entries.size() - path.size();
    auto parent = path.front().parent ? graph.entries.index_of(path.front().parent) : ValidationOrder::no_parent;
    const auto& visits = prior.visits;
    auto position = visits.begin();
    std::size_t depth = 1;
    if (parent != ValidationOrder::no_parent) {
        position = std::find_if(position, visits.end(), [parent](const auto& visit) { return visit.index == parent; });
        if (position == visits.end() || position->depth == std::numeric_limits<std::size_t>::max()) return false;
        depth = position->depth + 1;
        ++position;
    }
    if (path.size()-1 > std::numeric_limits<std::size_t>::max()-depth) return false;
    const auto& entry = graph.entries.indexed(index).second;
    for (; position != visits.end() && position->depth >= depth; ++position)
        if (position->depth == depth && sibling_precedes(entry, graph.entries.indexed(position->index).second))
            break;

    auto order = std::make_shared<ValidationOrder>();
    order->visits.reserve(graph.entries.size());
    order->visits.insert(order->visits.end(), visits.begin(), position);
    for (std::size_t i=0; i<path.size(); ++i) {
        order->visits.push_back({index+i, parent, depth+i});
        parent=index+i;
    }
    order->visits.insert(order->visits.end(), position, visits.end());
    install_validation_order(graph, limits, std::move(order));
    return true;
}
static std::size_t edit_tree_structure(Graph& staged, const std::vector<SceneNodeId>& remove_roots,
                                       std::vector<SceneNewNode>& create, const SceneLimits& limits) {
    auto prior = staged.entries.validation_order;
    const auto old_size = staged.entries.size();
    if (!prior || old_size < ValidationOrder::min_nodes_for_partial_projection
        || remove_roots.size() > 1
        || (!create.empty() && create.front().id <= staged.entries.indexed(old_size-1).first))
        prior.reset();
    for (std::size_t i=1; prior && i<create.size(); ++i)
        if (create[i].parent != create[i-1].id || create[i].id <= create[i-1].id) prior.reset();

    std::shared_ptr<ValidationOrder> retained;
    if (prior && !remove_roots.empty()) {
        const auto removed = staged.entries.find(remove_roots.front());
        if (removed == staged.entries.end() || !removed->second.children.empty()
            || !staged.entries.projection_admitted || !prior->accepts(limits)) {
            prior.reset();
        } else {
            retained = std::make_shared<ValidationOrder>(*prior);
            erase_leaf_visit(*retained, std::size_t(removed - staged.entries.begin()));
            prior = retained;
        }
    }
    const bool projected = prior && prior->accepts(limits) && staged.entries.projection_admitted;
    remove_subtrees(staged, remove_roots);
    const auto first_index = staged.entries.size();
    for (auto& entry : create) {
        if (!entry.id || staged.entries.count(entry.id))
            throw std::invalid_argument("zero or duplicate staged scene identity");
        if (entry.parent) (void)require(staged, entry.parent);
        if (staged.entries.size() >= limits.max_nodes
            || staged.next_sequence == std::numeric_limits<std::uint64_t>::max())
            throw std::length_error("staged scene node or sequence budget exceeded");
        validate_node(entry.node);
        if (entry.node.kind==SceneNodeKind::group)
            entry.node.intermediate_allocation=std::make_shared<SceneIntermediateAllocationState>();
        staged.entries.emplace(entry.id, Entry{std::move(entry.node), entry.parent, staged.next_sequence++, {}});
        siblings(staged, entry.parent).push_back(entry.id);
    }
    // Retained nodes came from an admitted graph and keep their descriptor.
    // Only the new entries can require an initial property or cache owner.
    for (const auto& added : create)
        prepare_node_allocation_owners(staged.entries.edit(added.id).edit_node());
    if (prior && !create.empty() && append_path_visits(staged, create, *prior, limits) && projected)
        return first_index;
    if (retained && create.empty()) {
        // Removing a leaf cannot change a surviving node's inherited
        // geometry. Active ancestor targets and live resource data remain
        // subject to the normal projection and budget checks.
        install_validation_order(staged, limits, std::move(retained));
        staged.entries.projection_admitted = true;
    }
    return ValidationOrder::no_parent;
}
SceneEdit Scene::stage_edit(const std::vector<SceneNodeId>& remove_roots,
                           std::vector<SceneNewNode> create) const {
    if (impl_->revision == std::numeric_limits<std::uint64_t>::max())
        throw std::length_error("scene mutation revision exhausted");
    SceneEdit result;
    result.data_ = std::make_unique<SceneEdit::Data>();
    auto& staged = result.data_->graph;
    staged = impl_->graph;
    const auto added = edit_tree_structure(staged, remove_roots, create, impl_->limits);
    result.data_->allocation_resets=allocation_resets(impl_->graph,staged);
    validate_graph(staged, impl_->limits, added);
    result.data_->allocation_versions=allocation_versions(staged);
    result.data_->owner = impl_->owner;
    result.data_->revision = impl_->revision;
    return result;
}
void Scene::edit_unpublished_tree(const std::vector<SceneNodeId>& remove_roots,
                                  std::vector<SceneNewNode> create) && {
    if (impl_->revision == std::numeric_limits<std::uint64_t>::max())
        throw std::length_error("scene mutation revision exhausted");
    Graph staged;
    staged.next_sequence = impl_->graph.next_sequence;
    staged.entries.swap(impl_->graph.entries);
    staged.roots.swap(impl_->graph.roots);
    ++impl_->revision;
    const auto added = edit_tree_structure(staged,remove_roots,create,impl_->limits);
    // Existing nodes retain enablement; recreated groups always own a fresh
    // target. A retained target can still require a format reset.
    auto resets = allocation_resets(impl_->graph,staged);
    validate_graph(staged,impl_->limits,added);
    impl_->graph.entries.swap(staged.entries);
    impl_->graph.roots.swap(staged.roots);
    impl_->graph.next_sequence = staged.next_sequence;
    publish_allocation_resets(resets);
}
SceneEdit Scene::stage_preserved_edit(const std::vector<SceneNodeId>& remove_roots,
                                     const std::vector<SceneCheckpointNode>& insert,
                                     std::uint64_t source_next_sequence) const {
    if (!source_next_sequence)
        throw std::invalid_argument("zero preserved scene creation high-water mark");
    if (impl_->revision == std::numeric_limits<std::uint64_t>::max())
        throw std::length_error("scene mutation revision exhausted");
    auto remaining = impl_->graph;
    remove_subtrees(remaining, remove_roots);
    if (insert.size() > impl_->limits.max_nodes - remaining.entries.size())
        throw std::length_error("preserved scene node budget exceeded");
    validate_checkpoint_count(remaining.entries.size() + insert.size(), impl_->limits,
                              maximum_checkpoint_bytes);
    std::vector<SceneCheckpointNode> merged;
    merged.reserve(remaining.entries.size() + insert.size());
    for (const auto& entry : remaining.entries)
        merged.push_back({entry.first, entry.second.node(), entry.second.parent, entry.second.sequence});
    for (const auto& entry : insert) {
        if (!entry.sequence || entry.sequence >= source_next_sequence)
            throw std::invalid_argument("preserved scene sequence exceeds its source high-water mark");
        merged.push_back(entry);
    }
    // This is value ingress, not authority to restore a foreign checkpoint.
    // The receiver owns the token; the ordinary replacement validator checks
    // the merged identities, ordering, hierarchy and resource limits together.
    return stage_replacement(merged, std::max(source_next_sequence, remaining.next_sequence));
}
SceneEdit Scene::stage_replacement(const std::vector<SceneCheckpointNode>& nodes,
                                   std::uint64_t next_sequence) const {
    if (impl_->revision == std::numeric_limits<std::uint64_t>::max())
        throw std::length_error("scene mutation revision exhausted");
    validate_checkpoint_count(nodes.size(), impl_->limits, maximum_checkpoint_bytes);
    if (!next_sequence) throw std::invalid_argument("zero portable scene creation high-water mark");
    SceneEdit result;
    result.data_ = std::make_unique<SceneEdit::Data>();
    auto& graph = result.data_->graph;
    std::set<std::uint64_t> sequences;
    for (const auto& entry : nodes) {
        if (!entry.id || !entry.sequence || entry.sequence >= next_sequence
            || !sequences.insert(entry.sequence).second)
            throw std::invalid_argument("invalid portable scene identity or creation sequence");
        validate_node(entry.node);
        if (!graph.entries.emplace(entry.id, Entry{entry.node, entry.parent, entry.sequence, {}}).second)
            throw std::invalid_argument("duplicate portable scene destination ID");
    }
    for (const auto& entry : nodes) {
        if (entry.parent && !graph.entries.count(entry.parent))
            throw std::invalid_argument("unknown portable scene destination parent");
        siblings(graph, entry.parent).push_back(entry.id);
    }
    validate_checkpoint_tree(graph);
    graph.next_sequence = std::max(next_sequence, impl_->graph.next_sequence);
    prepare_allocation_owners(graph);
    result.data_->allocation_resets=allocation_resets(impl_->graph,graph);
    validate_graph(graph, impl_->limits);
    result.data_->allocation_versions=allocation_versions(graph);
    result.data_->owner = impl_->owner;
    result.data_->revision = impl_->revision;
    return result;
}
std::optional<SceneEdit> Scene::stage_local_structure(const std::vector<SceneNodeId>& remove_roots,
        const std::vector<SceneNewNode>& create) const {
    const auto& source = impl_->graph;
    if (remove_roots.size() > 1 || (remove_roots.empty() && create.empty())) return {};
    const auto removed = remove_roots.empty() ? scene_root : remove_roots.front();
    const auto retired = source.entries.find(removed);
    if (!remove_roots.empty() && (retired == source.entries.end()
        || !retired->second.children.empty() || retired->second.node().intermediate.enabled
        || retired->second.node().has_intermediate_allocation_state())) return {};
    const auto parent = create.empty() ? retired->second.parent : create.front().parent;
    if (retired != source.entries.end() && retired->second.parent != parent) return {};
    auto largest = source.entries.empty() ? scene_root : source.entries.indexed(source.entries.size()-1).first;
    auto expected_parent = parent;
    for (const auto& row : create) {
        if (row.id <= largest || row.parent != expected_parent || row.node.intermediate.enabled
            || row.node.has_intermediate_allocation_state()) return {};
        largest = row.id;
        expected_parent = row.id;
    }
    for (auto ancestor = parent; ancestor != scene_root;) {
        const auto found = source.entries.find(ancestor);
        if (found == source.entries.end() || found->second.node().intermediate.enabled
            || found->second.node().has_intermediate_allocation_state()) return {};
        ancestor = found->second.parent;
    }
    if (impl_->revision == std::numeric_limits<std::uint64_t>::max())
        throw std::length_error("scene mutation revision exhausted");

    SceneEdit edit;
    edit.data_ = std::make_unique<SceneEdit::Data>();
    auto& placement = edit.data_->placement.emplace();
    placement.next_sequence = source.next_sequence;
    if (retired != source.entries.end()) placement.removed = std::size_t(retired - source.entries.begin());
    const auto edit_siblings = [&](auto& ids) {
        if (retired != source.entries.end()) {
            const auto found = std::find(ids.begin(), ids.end(), removed);
            if (found == ids.end()) throw std::logic_error("scene leaf is missing from its sibling list");
            ids.erase(found);
        }
        if (!create.empty()) ids.push_back(create.front().id);
    };
    if (parent == scene_root) edit_siblings(placement.roots.emplace(source.roots));

    // Keep the existing target-isolation rule for groups with a shared or
    // materialized allocation. Cold, exclusively owned targets stay put.
    std::map<const SceneIntermediateAllocationState*, std::shared_ptr<SceneIntermediateAllocationState>> copies;
    for (const auto& row : source.entries) {
        if (row.first == removed) continue;
        const auto& node = row.second.node();
        const bool isolate = node.kind == SceneNodeKind::group && !row.second.exclusive_cold_copy(1);
        if (row.first != parent && !isolate) continue;
        auto& retained = placement.retained.emplace_back(row).second;
        if (row.first == parent) edit_siblings(retained.children.edit());
        if (isolate) {
            const auto& target = node.intermediate_allocation;
            if (target) {
                auto& copy = copies[target.get()];
                if (!copy) copy = std::make_shared<SceneIntermediateAllocationState>(*target);
                retained.set_group_allocation(copy);
            } else retained.set_group_allocation(std::make_shared<SceneIntermediateAllocationState>());
        }
    }
    const auto kept = source.entries.size() - (retired != source.entries.end());
    placement.appended.reserve(std::min(create.size(), impl_->limits.max_nodes - kept));
    for (const auto& row : create) {
        if (placement.appended.size() >= impl_->limits.max_nodes - kept
            || placement.next_sequence == std::numeric_limits<std::uint64_t>::max())
            throw std::length_error("staged scene node or sequence budget exceeded");
        validate_node(row.node);
        auto node = row.node;
        if (node.kind == SceneNodeKind::group)
            node.intermediate_allocation = std::make_shared<SceneIntermediateAllocationState>();
        prepare_node_allocation_owners(node);
        if (!placement.appended.empty()) placement.appended.back().second.children.edit().push_back(row.id);
        placement.appended.emplace_back(row.id, Entry{std::move(node), row.parent, placement.next_sequence++, {}});
    }
    PlacedGraph staged{{source.entries, placement}, placement.roots ? *placement.roots : source.roots};
    const auto& prior = source.entries.validation_order;
    auto appended = ValidationOrder::no_parent;
    auto images = RetainedImageProjection::validate;
    if (prior && source.entries.projection_admitted && prior->accepts(impl_->limits)) {
        auto retained_order = prior;
        if (placement.removed != ValidationOrder::no_parent) {
            auto order = std::make_shared<ValidationOrder>(*prior);
            erase_leaf_visit(*order, placement.removed);
            retained_order = std::move(order);
        }
        if (!create.empty() && append_path_visits(staged, create, *retained_order, impl_->limits)) appended = kept;
        else if (create.empty()) {
            auto order = std::make_shared<ValidationOrder>(*retained_order);
            install_validation_order(staged, impl_->limits, std::move(order));
            staged.entries.projection_admitted = true;
        }
        // The edit keeps all surviving parent chains. Their admitted crop,
        // affine and style remain valid if the borrowed pixel layout agrees.
        // New rows and externally mutable masks/samplers still visit preflight.
        if ((appended!=ValidationOrder::no_parent || staged.entries.projection_admitted)
            && retained_image_layouts_match(source,placement.removed,impl_->limits))
            images=RetainedImageProjection::admitted;
    }
    // As with node projection, borrowed memo refresh may outlive a failed
    // validation. A later attempt must prove the source projection again.
    source.entries.projection_admitted = false;
    edit.data_->allocation_resets = allocation_resets(Graph{}, staged);
    validate_local_graph(staged, impl_->limits, appended, images);
    placement.storage = source.entries.prepare_storage(staged.entries.size(), impl_->limits.max_nodes);
    placement.order = std::move(staged.entries.validation_order);
    placement.projection_admitted = staged.entries.projection_admitted;
    edit.data_->allocation_versions = allocation_versions(staged);
    edit.data_->owner = impl_->owner;
    edit.data_->revision = impl_->revision;
    return edit;
}
bool Scene::can_commit_edit(const SceneEdit& edit) const noexcept {
    return edit.data_ && edit.data_->owner == impl_->owner
        && edit.data_->revision == impl_->revision
        && impl_->revision != std::numeric_limits<std::uint64_t>::max()
        && allocation_versions_current(edit.data_->allocation_versions);
}
bool Scene::commit_edit(SceneEdit&& edit) noexcept {
    if (!can_commit_edit(edit)) return false;
    auto& graph = impl_->graph;
    if (auto& placement = edit.data_->placement) {
        graph.entries.commit_structure(placement->removed, placement->retained, placement->appended, placement->storage);
        if (placement->roots) graph.roots.swap(*placement->roots);
        graph.next_sequence = placement->next_sequence;
        graph.entries.validation_order = std::move(placement->order);
        graph.entries.projection_admitted = placement->projection_admitted;
    } else {
        auto& staged = edit.data_->graph;
        graph.entries.swap(staged.entries);
        graph.roots.swap(staged.roots);
        std::swap(graph.next_sequence, staged.next_sequence);
    }
    ++impl_->revision;
    publish_allocation_resets(edit.data_->allocation_resets);
    edit.data_.reset();
    return true;
}
bool Scene::contains(SceneNodeId id) const noexcept { return impl_->graph.entries.find(id) != impl_->graph.entries.end(); }
std::size_t Scene::size() const noexcept { return impl_->graph.entries.size(); }
void Scene::validate_retained_metadata() const { validate_graph(impl_->graph, impl_->limits); }
bool Scene::matches_current_descriptor(SceneNodeId id, const Scene& current) const {
    return require(impl_->graph,id).matches_current(require(current.impl_->graph,id));
}
void Scene::visit_owned_nodes(const std::function<void(SceneNodeId, const SceneNode&)>& visit) const {
    if (!visit) throw std::invalid_argument("scene retained-node admission requires a visitor");
    for (const auto& entry : impl_->graph.entries) visit(entry.first, entry.second.node());
}
const SceneNode& Scene::node_readonly(SceneNodeId id) const { return require(impl_->graph,id).node(); }
SceneNode Scene::node(SceneNodeId id) const { return require(impl_->graph, id).node(); }
SceneNodeId Scene::parent(SceneNodeId id) const { return require(impl_->graph, id).parent; }
std::vector<SceneNodeId> Scene::preorder_ids(SiblingOrder direction) const {
    const auto& graph = impl_->graph;
    const bool descending = direction == SiblingOrder::descending;
    std::vector<SceneNodeId> result;
    result.reserve(graph.entries.size());
    // Projection admission already orders parents before children and sorts
    // siblings by their typed keys. A structural or ordering edit drops the
    // plan or replaces it in the same Scene transaction.
    if (const auto& plan = graph.entries.validation_order) {
        if (!descending) {
            for (const auto& visit : plan->visits)
                result.push_back(graph.entries.indexed(visit.index).first);
        } else {
            // Reverse the postorder, not the preorder. The front of result
            // holds the still-open ancestor chain. Finished subtrees fill
            // from the back, so this also handles arbitrary nesting in O(n).
            result.resize(plan->visits.size());
            std::size_t depth = 0, tail = result.size();
            for (const auto& visit : plan->visits) {
                if (!visit.depth || visit.depth > depth + 1)
                    throw std::logic_error("invalid scene traversal depth");
                while (depth >= visit.depth) result[--tail] = result[--depth];
                result[depth++] = graph.entries.indexed(visit.index).first;
            }
            // The remaining chain is already in parent-first order.
        }
        return result;
    }
    // An unprojected Scene has no retained order yet.
    std::vector<SceneNodeId> stack;
    const auto append = [&](SceneNodeId id) {
        const auto children = ordered_children(graph, id);
        if (descending) stack.insert(stack.end(), children.begin(), children.end());
        else stack.insert(stack.end(), children.rbegin(), children.rend());
    };
    append(scene_root);
    while (!stack.empty()) {
        const auto id = stack.back();
        stack.pop_back();
        result.push_back(id);
        append(id);
    }
    return result;
}
std::vector<SceneNodeId> Scene::children(SceneNodeId id) const {
    const auto ordered=ordered_children(impl_->graph,id);
    return {ordered.begin(),ordered.end()};
}
SceneIntermediateExtent Scene::query_intermediate_extent(SceneNodeId id,const SceneContent& content) const {
    const auto& value=require(impl_->graph,id).node();
    if (value.kind!=SceneNodeKind::group) throw std::invalid_argument("intermediate extent query requires a group");
    validate_graph(impl_->graph,impl_->limits);
    for (const auto& item : content) (void)require(impl_->graph,item.first);
    return intermediate_extent(impl_->graph,id,impl_->limits,&content);
}
std::vector<SceneDrawableGeometry> Scene::drawable_geometry() const {
    validate_graph(impl_->graph,impl_->limits);
    std::vector<SceneDrawableGeometry> result;
    result.reserve(impl_->graph.entries.size());
    (void)traverse(impl_->graph,impl_->limits,1,1,{0,0,0,0},nullptr,&result);
    return result;
}
DrawList Scene::flatten(unsigned width, unsigned height, Color clear) const {
    // Recheck retained pixel metadata before emitting a frame. Sharing const images
    // preserves ownership, not protection against external mutable aliases.
    return flatten_frame(impl_->graph, impl_->limits, width, height, clear, nullptr, nullptr);
}
DrawList Scene::flatten(unsigned width, unsigned height, Color clear, const SceneContent& content) const {
    return flatten(width, height, clear, content, {});
}
DrawList Scene::flatten(unsigned width, unsigned height, Color clear, const SceneContent& content,
                        const std::vector<DrawQuad>& overlay) const {
    return flatten_frame(impl_->graph, impl_->limits, width, height, clear, &content, &overlay);
}
DrawList Scene::flatten(unsigned width, unsigned height, Color clear, SceneRasterCache& cache) const {
    return flatten_frame(impl_->graph, impl_->limits, width, height, clear, nullptr, nullptr, cache.impl_.get());
}
DrawList Scene::flatten(unsigned width, unsigned height, Color clear, const SceneContent& content,
                        const std::vector<DrawQuad>& overlay, SceneRasterCache& cache) const {
    return flatten_frame(impl_->graph, impl_->limits, width, height, clear, &content, &overlay, cache.impl_.get());
}
DrawList Scene::flatten(unsigned width, unsigned height, Color clear, const SceneContent& content,
                       const std::vector<DrawQuad>& overlay, const SceneAttachments& attachments) const {
    return flatten(width, height, clear, content, overlay, attachments,
        std::shared_ptr<SceneIntermediateRenderer>{});
}
DrawList Scene::flatten(unsigned width, unsigned height, Color clear, const SceneContent& content,
                       const std::vector<DrawQuad>& overlay, const SceneAttachments& attachments,
                       std::shared_ptr<SceneIntermediateRenderer> renderer) const {
    AttachmentViews views;
    for (const auto& entry : attachments) for (const auto& attachment : entry.second) {
        if (!attachment.scene || attachment.scene.get() == this)
            throw std::invalid_argument("missing or self-referential scene attachment");
        views.emplace(&attachment,&attachment.scene->impl_->graph);
    }
    return flatten_frame(impl_->graph,impl_->limits,width,height,clear,&content,&overlay,
        nullptr,&attachments,&views,nullptr,nullptr,renderer);
}
bool Scene::admit_borrowed_preflight() const {
    for (const auto& entry : impl_->graph.entries) {
        const auto& node = entry.second.node();
        if (!node.matrix_cache || (node.kind == SceneNodeKind::image && !node.ordinary_cache)
            || ((node.ordinary_mask || node.intermediate.mask) && !node.ordinary_mask_transition)
            || (node.kind == SceneNodeKind::group && !node.intermediate_allocation)
            || (node.intermediate_allocation && node.intermediate_allocation->raw_format != node.intermediate.raw_format))
            return false;
    }
    // Recheck the same retained resources, including hidden nodes, as
    // copy_from's admission. Only validation memos can change here.
    validate_retained_metadata();
    return true;
}

void Scene::preflight(unsigned width,unsigned height,Color clear,const SceneContent& content,
        const std::vector<DrawQuad>& overlay,const SceneAttachments& attachments,
        const SceneRasterCache* last_display,std::shared_ptr<SceneIntermediateRenderer> renderer,
        bool isolate_borrowed_owners) const {
    AttachmentViews views;
    for(const auto& entry:attachments)for(const auto& attachment:entry.second) {
        if(!attachment.scene || attachment.scene.get()==this)
            throw std::invalid_argument("missing or self-referential scene attachment");
        views.emplace(&attachment,&attachment.scene->impl_->graph);
    }
    // Intermediate rasterizers can publish cache/mask results for their
    // inputs. Only the borrowed root's owners need transient copies here.
    std::optional<PreflightOwners> isolated;
    if (isolate_borrowed_owners) isolated.emplace();
    const PreflightCache preflight{last_display ? last_display->impl_.get() : nullptr, isolated ? &*isolated : nullptr};
    (void)flatten_frame(impl_->graph,impl_->limits,width,height,clear,&content,&overlay,
        nullptr,&attachments,&views,nullptr,nullptr,renderer,&preflight);
}
DrawList Scene::flatten(unsigned width, unsigned height, Color clear, const SceneContent& content,
                       const std::vector<DrawQuad>& overlay, const SceneAttachments& attachments,
                       SceneRasterCache& cache) const {
    AttachmentViews views;
    for (const auto& entry : attachments) for (const auto& attachment : entry.second) {
        if (!attachment.scene || attachment.scene.get() == this)
            throw std::invalid_argument("missing or self-referential scene attachment");
        views.emplace(&attachment,&attachment.scene->impl_->graph);
    }
    return flatten_frame(impl_->graph,impl_->limits,width,height,clear,&content,&overlay,cache.impl_.get(),&attachments,&views);
}
DrawList Scene::flatten_surface_outputs(unsigned width, unsigned height, Color clear,
        const SceneContent& content, const std::vector<DrawQuad>& overlay,
        const SceneAttachments& attachments, SurfaceCache& outputs, SceneRasterCache* cache,
        SceneSurfaceOutputPublication* publication, std::shared_ptr<SceneIntermediateRenderer> renderer) const {
    AttachmentViews views;
    for (const auto& entry : attachments) for (const auto& attachment : entry.second) {
        if (!attachment.scene || attachment.scene.get() == this)
            throw std::invalid_argument("missing or self-referential scene attachment");
        views.emplace(&attachment, &attachment.scene->impl_->graph);
    }
    return flatten_frame(impl_->graph, impl_->limits, width, height, clear, &content, &overlay,
        cache ? cache->impl_.get() : nullptr, &attachments, &views, &outputs, publication,renderer);
}
std::shared_ptr<SurfaceSourceOwner> Scene::intermediate_surface(SceneNodeId id) const {
    const auto& actual = require(impl_->graph, id).node();
    if (actual.kind != SceneNodeKind::group || !actual.intermediate.enabled
        || !actual.intermediate_allocation) return {};
    return actual.intermediate_allocation->surface;
}
void Scene::validate_checkpoint_capture(std::size_t maximum_payload) const {
    validate_checkpoint_budget(maximum_payload);
    const auto& graph = impl_->graph;
    validate_checkpoint_count(graph.entries.size(), impl_->limits, maximum_payload);
    validate_graph(graph, impl_->limits);
    // Live Group entries already have allocation cells. Independent capture
    // copies each cell once and shares its retained payload, so it has the same
    // charge as this view. Count the original owners without allocating copies.
    (void)checkpoint_payload(graph.entries, maximum_payload,
        [](const auto& entry) -> const SceneNode& { return entry.second.node(); });
}
SceneCheckpoint Scene::export_checkpoint(std::size_t maximum_payload) const {
    validate_checkpoint_budget(maximum_payload);
    const auto& graph = impl_->graph;
    validate_checkpoint_count(graph.entries.size(), impl_->limits, maximum_payload);
    validate_graph(graph, impl_->limits);
    SceneCheckpoint result;
    result.nodes.reserve(graph.entries.size());
    auto captured=graph;
    copy_allocation_owners(captured,SceneRenderStateCopy::independent);
    for (const auto& entry : captured.entries)
        result.nodes.push_back({entry.first, entry.second.node(), entry.second.parent, entry.second.sequence});
    result.next_sequence = graph.next_sequence;
    result.payload_bytes = checkpoint_payload(result, maximum_payload);
    result.owner_ = impl_->owner;
    return result;
}
void Scene::restore_checkpoint(const SceneCheckpoint& checkpoint, std::size_t maximum_payload) {
    validate_checkpoint_budget(maximum_payload);
    if (checkpoint.owner_ != impl_->owner || checkpoint.version != SceneCheckpoint::current_version)
        throw std::invalid_argument("foreign, uncaptured or unsupported scene checkpoint");
    validate_checkpoint_count(checkpoint.nodes.size(), impl_->limits, maximum_payload);
    if (!checkpoint.next_sequence || checkpoint.next_sequence > impl_->graph.next_sequence)
        throw std::invalid_argument("unissued scene checkpoint creation sequence");
    if (checkpoint_payload(checkpoint, maximum_payload) != checkpoint.payload_bytes)
        throw std::invalid_argument("inconsistent scene checkpoint payload accounting");
    Graph staged;
    std::set<std::uint64_t> sequences;
    for (const auto& entry : checkpoint.nodes) {
        if (!entry.id || !entry.sequence || entry.sequence >= checkpoint.next_sequence
            || !sequences.insert(entry.sequence).second)
            throw std::invalid_argument("invalid or duplicate scene checkpoint identity");
        validate_node(entry.node);
        if (!staged.entries.emplace(entry.id, Entry{entry.node, entry.parent, entry.sequence, {}}).second)
            throw std::invalid_argument("duplicate scene checkpoint node ID");
    }
    for (const auto& entry : checkpoint.nodes) {
        if (entry.parent != scene_root && staged.entries.find(entry.parent) == staged.entries.end())
            throw std::invalid_argument("unknown scene checkpoint parent");
        siblings(staged, entry.parent).push_back(entry.id);
    }
    validate_checkpoint_tree(staged);
    copy_allocation_owners(staged,SceneRenderStateCopy::independent);
    staged.next_sequence = impl_->graph.next_sequence;
    impl_->commit(staged);
}
} // namespace selenis
