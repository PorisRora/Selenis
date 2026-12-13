// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/layer_tree.hpp"
#include <array>
#include <atomic>
#include <cstring>
#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <stdexcept>
#include <type_traits>

namespace selenis {
namespace {
void validate_limits(LayerTreeLimits limits) {
    if (!limits.max_nodes || limits.max_nodes > LayerTree::maximum_nodes
        || !limits.max_depth || limits.max_depth > LayerTree::maximum_depth
        || !limits.max_name_bytes || limits.max_name_bytes > LayerTree::maximum_name_bytes
        || !limits.max_metadata_bytes || limits.max_metadata_bytes > LayerTree::maximum_metadata_bytes)
        throw std::invalid_argument("layer tree limits must be positive and within project bounds");
}
std::int32_t parse_segment(std::string_view text) {
    auto digits = text;
    const bool negative = !digits.empty() && digits.front() == '-';
    if (negative) digits.remove_prefix(1);
    if (digits.empty())
        throw std::invalid_argument("layer path requires signed decimal segments");
    const std::uint32_t limit = negative ? UINT32_C(2147483648) : UINT32_C(2147483647);
    std::uint32_t magnitude = 0;
    for (const char byte : digits) {
        if (byte < '0' || byte > '9')
            throw std::invalid_argument("layer path requires signed decimal segments");
        const auto digit = static_cast<std::uint32_t>(byte - '0');
        if (magnitude > (limit - digit) / 10)
            throw std::invalid_argument("layer segment exceeds signed-int range");
        magnitude = magnitude * 10 + digit;
    }
    if (negative && magnitude == UINT32_C(2147483648))
        return std::numeric_limits<std::int32_t>::min();
    const auto value = static_cast<std::int32_t>(magnitude);
    return negative ? -value : value;
}
void validate_kind(LayerTreeKind kind) {
    if (kind != LayerTreeKind::group && kind != LayerTreeKind::wrapped)
        throw std::invalid_argument("invalid layer tree kind");
}
void validate_anchor(Point anchor) {
    if (!std::isfinite(anchor.x) || !std::isfinite(anchor.y)
        || std::abs(anchor.x) > 1000000 || std::abs(anchor.y) > 1000000)
        throw std::invalid_argument("layer anchor must be finite within project coordinate bounds");
}
std::size_t entry_bytes(std::size_t name_bytes, std::size_t identifier_bytes = 0) noexcept {
    // Both the map key and the entry own the retained name. Path bounds make
    // this arithmetic representable; capacities/allocator overhead are separate.
    return sizeof(LayerTree::Entries::value_type) + 2 * name_bytes + identifier_bytes;
}
bool matches_child(const LayerTreeEntry& child, SceneNodeId parent,
                   const LayerPathSegment& segment) noexcept {
    return child.parent == parent && child.sibling_kind == segment.kind
        && child.sibling == segment.number && child.sibling_name == segment.identifier;
}
LayerTree::Entries::const_iterator find_child(const LayerTree::Entries& entries,
                                              SceneNodeId parent, const LayerPathSegment& segment,
                                              std::string_view parent_prefix = {}) {
    auto found = parent_prefix.empty() ? entries.begin() : entries.lower_bound(parent_prefix);
    for (; found != entries.end(); ++found) {
        const auto& pair = *found;
        const auto& child = pair.second;
        if (!parent_prefix.empty() && pair.first.compare(0, parent_prefix.size(), parent_prefix) != 0)
            break;
        if (matches_child(child, parent, segment)) return found;
    }
    return entries.end();
}
LayerTree::Entries::const_iterator find_path_child(const LayerTree::Entries& entries,
                                                   const LayerTreeEntry* parent,
                                                   std::string_view requested_name,
                                                   std::size_t child_offset,
                                                   const LayerPathSegment& segment) {
    const auto parent_id = parent ? parent->id : scene_root;
    const auto exact = entries.find(requested_name);
    if (exact != entries.end() && matches_child(exact->second, parent_id, segment)) return exact;

    // An empty or identifier key has a single spelling. Only numeric keys
    // can need an identity search after probing the stored parent path.
    const bool numeric = segment.kind == SiblingKeyKind::numeric;
    if (!parent) return numeric ? find_child(entries, parent_id, segment) : entries.end();

    if (requested_name.substr(0, child_offset - 1) == parent->name) {
        const auto parent_prefix = requested_name.substr(0, child_offset);
        return numeric ? find_child(entries, parent_id, segment, parent_prefix) : entries.end();
    }

    // Rebase the child lookup on the parent's retained spelling after a
    // numeric alias in the requested ancestry.
    auto retained_prefix = parent->name + '.';
    if (numeric) return find_child(entries, parent_id, segment, retained_prefix);
    retained_prefix.append(requested_name.substr(child_offset));
    return entries.find(retained_prefix);
}
LayerTree::Entries::const_iterator find_path(const LayerTree::Entries& entries,
                                            const LayerPath& path) {
    const LayerTreeEntry* parent = nullptr;
    auto found = entries.end();
    const std::string_view spelling = path.name();
    std::size_t offset = 0;
    for (std::size_t index = 0; index < path.components().size(); ++index) {
        const auto dot = spelling.find('.', offset);
        const auto& segment = path.components()[index];
        found = find_path_child(entries, parent, spelling.substr(0, dot), offset, segment);
        if (found == entries.end()) return found;
        if (index + 1 < path.components().size() && found->second.kind != LayerTreeKind::group)
            return entries.end(); // A wrapped ancestor exposes no descendants.
        parent = &found->second;
        if (dot != spelling.npos) offset = dot + 1;
    }
    return found;
}
std::string_view original_key(const LayerTreeEntry& entry) noexcept {
    const auto dot = entry.name.rfind('.');
    return std::string_view(entry.name).substr(dot == entry.name.npos ? 0 : dot + 1);
}
bool sibling_less(const LayerTreeEntry& left, const LayerTreeEntry& right) noexcept {
    return compare_sibling_keys(left.sibling_kind, left.sibling, left.sibling_name,
                                right.sibling_kind, right.sibling, right.sibling_name) < 0;
}
void append_children(const LayerTree::Entries& entries, SceneNodeId parent, std::string_view parent_prefix,
                     std::vector<const LayerTreeEntry*>& result) {
    const auto offset = result.size();
    auto child = parent_prefix.empty() ? entries.begin() : entries.lower_bound(parent_prefix);
    for (; child != entries.end(); ++child) {
        if (!parent_prefix.empty() && child->first.compare(0, parent_prefix.size(), parent_prefix) != 0)
            break;
        if (child->second.parent == parent) result.push_back(&child->second);
    }
    std::sort(result.begin() + offset, result.end(), [](const auto* left, const auto* right) {
        return sibling_less(*left, *right);
    });
}
std::vector<const LayerTreeEntry*> child_entries(const LayerTree::Entries& entries,
                                                SceneNodeId parent,
                                                std::string_view parent_prefix = {}) {
    std::vector<const LayerTreeEntry*> result;
    append_children(entries, parent, parent_prefix, result);
    return result;
}
void collect_removed(const LayerTree::Entries& entries, const LayerTreeEntry& root,
                     LayerTreeChanges& changes, std::string_view requested_name) {
    std::vector<const LayerTreeEntry*> pending{&root};
    changes.remove_roots.push_back(root.id);
    while (!pending.empty()) {
        const auto* current = pending.back();
        pending.pop_back();
        changes.removed.push_back(*current);
        changes.removed_ids.push_back(current->id);
        // The selected root uses the caller's exact spelling. Descendants use
        // their stored keys, independently of the lookup's numeric identity.
        changes.removed_names.push_back(std::string(requested_name)
            + current->name.substr(root.name.size()));
        if (current->kind == LayerTreeKind::wrapped) continue;
        // Every admitted descendant has its actual parent's stored name as
        // a prefix. A real empty-key group still has a "." descendant prefix.
        const auto children = child_entries(entries, current->id, current->name + '.');
        pending.insert(pending.end(), children.rbegin(), children.rend());
    }
}
} // namespace

// The public directory stays independently owned and keeps std::map's
// iteration/lookup contract. A family may retain one released, bounded
// directory. Successive staging snapshots often differ by just a leaf.
struct LayerTree::EntryTable {
    static constexpr std::size_t max_spare_nodes=512;
    struct Family {
        Entries spare;
        std::uint64_t spare_version=0;
        std::atomic<std::uint64_t> clock{0};
        std::atomic_flag in_use=ATOMIC_FLAG_INIT;
        std::uint64_t next_version() noexcept {
            auto old=clock.load(std::memory_order_relaxed);
            while (old!=std::numeric_limits<std::uint64_t>::max()) {
                if (clock.compare_exchange_weak(old,old+1,std::memory_order_relaxed)) return old+1;
            }
            return 0;
        }
    };
    struct Names {
        std::array<char,256> bytes;
        std::array<std::uint16_t,8> ends{};
        std::size_t count=0;
        bool complete=true;
        std::string_view at(std::size_t i) const noexcept {
            const auto begin=i?ends[i-1]:0;
            return {bytes.data()+begin,std::size_t(ends[i]-begin)};
        }
        void add(std::string_view key) noexcept {
            if (!complete) return;
            for (std::size_t i=0;i<count;++i) if (at(i)==key) return;
            const auto used=count?ends[count-1]:0;
            if (count==ends.size() || key.size()>bytes.size()-used) { complete=false;return; }
            if (!key.empty()) std::memcpy(bytes.data()+used,key.data(),key.size());
            ends[count++]=static_cast<std::uint16_t>(used+key.size());
        }
    };
    std::shared_ptr<Family> family;
    Entries rows;
    std::uint64_t parent=0,version=0;
    Names names;
    bool copied_values=true;
    explicit EntryTable(std::shared_ptr<Family> owner):family(std::move(owner)) {}
    ~EntryTable() {
        if (!version || !copied_values || rows.size()<16 || rows.size()>max_spare_nodes ||
            family->in_use.test_and_set(std::memory_order_acquire)) return;
        if (version>family->spare_version) {
            rows.swap(family->spare);
            family->spare_version=version;
        }
        family->in_use.clear(std::memory_order_release);
        // Destruction of any displaced rows happens after releasing the family.
    }
    bool take_predecessor(const EntryTable& source) {
        if (source.rows.size()<16 || source.rows.size()>max_spare_nodes ||
            family->in_use.test_and_set(std::memory_order_acquire)) return false;
        const auto saved=family->spare_version;
        const bool exact=saved && saved==source.version;
        const bool previous=saved && saved==source.parent && source.names.complete;
        if (exact || previous) {
            rows.swap(family->spare);
            family->spare_version=0;
        }
        family->in_use.clear(std::memory_order_release);
        if (!exact && !previous) return false;
        if (!exact) {
            for (std::size_t i=0;i<source.names.count;++i) {
                const auto key=source.names.at(i);
                const auto before=rows.find(key);
                const auto after=source.rows.find(key);
                if (before!=rows.end()) rows.erase(before);
                if (after!=source.rows.end()) rows.emplace(*after);
            }
        }
        return true;
    }
};
const LayerTree::Entries& LayerTree::EntryValue::read() const noexcept {
    static const Entries empty;
    return value_?value_->rows:empty;
}
std::shared_ptr<LayerTree::EntryTable> LayerTree::EntryValue::detach() const {
    auto result = std::make_shared<EntryTable>(value_ ? value_->family : std::make_shared<EntryTable::Family>());
    if (value_) {
        if (!result->take_predecessor(*value_)) result->rows = value_->rows;
        result->parent = value_->version;
    }
    return result;
}
LayerTree::Entries& LayerTree::EntryValue::edit(std::string_view key,bool copied_values) {
    if (!unique()) value_ = detach();
    // A fresh serial is assigned before the caller's possibly throwing
    // insert. A failed insert still describes its unchanged, private rows.
    value_->version=value_->family->next_version();
    value_->names.add(key);
    value_->copied_values=value_->copied_values && copied_values;
    return value_->rows;
}
LayerPath LayerPath::parse(std::string_view name, LayerTreeLimits limits) {
    validate_limits(limits);
    if (name.size() > limits.max_name_bytes)
        throw std::length_error("layer path name budget exceeded");
    std::vector<std::int32_t> parts;
    std::vector<LayerPathSegment> components;
    auto remaining = name;
    while (true) {
        if (parts.size() == limits.max_depth)
            throw std::length_error("layer path depth budget exceeded");
        const auto dot = remaining.find('.');
        const auto part = remaining.substr(0, dot);
        // Fixed Rev3294 CStringUtil::ReadString (0x635d74) stops at the delimiter
        // and copies zero bytes between adjacent dots, so an empty key is a real
        // segment. A wholly empty name is parsed the same way (project policy).
        if (part.empty()) {
            parts.push_back(0);
            components.push_back({0, {}, SiblingKeyKind::empty});
        } else if (sibling_identifier(part)) {
            parts.push_back(0);
            components.push_back({0, std::string(part), SiblingKeyKind::identifier});
        } else {
            const auto number = parse_segment(part);
            parts.push_back(number);
            components.push_back({number, {}});
        }
        if (dot == remaining.npos) break;
        remaining.remove_prefix(dot + 1);
    }
    return LayerPath(std::string(name), std::move(parts), std::move(components));
}
const std::vector<std::int32_t>& LayerPath::segments() const {
    for (const auto& part : components_)
        if (part.kind != SiblingKeyKind::numeric) throw std::logic_error("nonnumeric path has no numeric-only segment list");
    return segments_;
}

LayerTree::LayerTree(LayerTreeLimits limits) : limits_(limits) { validate_limits(limits); }
LayerTree::LayerTree(const LayerTree& other)
    : limits_(other.limits_), entries_(other.entries_),
      metadata_bytes_(other.metadata_bytes_), next_id_(other.next_id_) {}
LayerTree& LayerTree::operator=(const LayerTree& other) {
    if (this != &other) {
        LayerTree staged(other);
        swap(staged);
    }
    return *this;
}
LayerTree::LayerTree(LayerTree&& other) noexcept
    : limits_(other.limits_), entries_(std::move(other.entries_)),
      metadata_bytes_(other.metadata_bytes_), next_id_(other.next_id_) {
    other.entries_.clear();
    other.metadata_bytes_ = 0;
    other.advance_portable_revision();
}
LayerTree& LayerTree::operator=(LayerTree&& other) noexcept {
    if (this != &other) {
        LayerTree staged(std::move(other));
        swap(staged);
    }
    return *this;
}
void LayerTree::swap(LayerTree& other) noexcept {
    if (this == &other) return;
    static_assert(std::is_nothrow_swappable_v<Entries>);
    static_assert(std::is_nothrow_swappable_v<LayerTreeLimits>);
    entries_.swap(other.entries_);
    std::swap(limits_, other.limits_);
    std::swap(metadata_bytes_, other.metadata_bytes_);
    std::swap(next_id_, other.next_id_);
    advance_portable_revision();
    other.advance_portable_revision();
}
void LayerTree::retain_id_high_water(const LayerTree& live) noexcept {
    if (next_id_ < live.next_id_) {
        next_id_ = live.next_id_;
        advance_portable_revision();
    }
}
void LayerTree::advance_portable_revision() noexcept {
    if (portable_revision_ == std::numeric_limits<std::uint64_t>::max()) {
        // Tokens retain the old owner. Dropping it prevents revision rollover
        // from reviving any preparation, without allocating in publication.
        portable_owner_.reset();
        portable_revision_ = 0;
    } else {
        ++portable_revision_;
    }
}

LayerTreeChanges LayerTree::stage_replace(std::string_view name, Point anchor, LayerTreeKind kind) {
    auto result = stage_replace_if_reachable(name, anchor, kind);
    if (result.outcome == LayerTreeReplaceOutcome::blocked_parent)
        throw std::invalid_argument("wrapped layer cannot be a path parent");
    return std::move(result.changes);
}

LayerTreeReplaceResult LayerTree::stage_replace_if_reachable(
    std::string_view name, Point anchor, LayerTreeKind kind) {
    auto edit = prepare_replacement(name, anchor, kind);
    if (!edit.empty()) {
        prepare_placement_commit(edit);
        if (!commit_placement(std::move(edit))) std::terminate();
    }
    return std::move(edit.result_);
}

LayerTree::PlacementEdit LayerTree::prepare_replacement(
    std::string_view name, Point anchor, LayerTreeKind kind) {
    const auto path = LayerPath::parse(name, limits_);
    validate_kind(kind);
    validate_anchor(anchor);
    if (kind == LayerTreeKind::group && (anchor.x != 0 || anchor.y != 0))
        throw std::invalid_argument("layer group anchor must be zero");

    PlacementEdit edit;
    edit.metadata_bytes_ = metadata_bytes_;
    edit.next_id_ = next_id_;
    auto& changes = edit.result_.changes;
    const auto& components = path.components();
    const std::string_view spelling = path.name();
    SceneNodeId parent = scene_root;
    std::string parent_name;
    std::string_view retained_leaf;
    std::size_t offset = 0;
    std::size_t index = 0;
    for (; index < components.size(); ++index) {
        const auto dot = spelling.find('.', offset);
        const auto key = spelling.substr(offset, dot == spelling.npos ? dot : dot - offset);
        std::string full = parent_name;
        if (parent != scene_root) full += '.';
        full += key;
        const auto& segment = components[index];
        auto existing = entries_.find(full);
        // Only a numeric key can match a differently spelled child.
        if (existing == entries_.end() && segment.kind == SiblingKeyKind::numeric)
            existing = find_child(entries_, parent, segment);
        if (existing == entries_.end()) break;
        if (index + 1 == components.size()) {
            retained_leaf = original_key(existing->second);
            collect_removed(entries_, existing->second, changes, spelling);
            break;
        }
        if (existing->second.kind == LayerTreeKind::wrapped) {
            edit.result_.outcome = LayerTreeReplaceOutcome::blocked_parent;
            edit.result_.blocked_parent = existing->second;
            return edit;
        }
        parent = existing->second.id;
        parent_name = existing->second.name;
        offset = dot + 1;
    }
    for (const auto& removed : changes.removed)
        edit.metadata_bytes_ -= entry_bytes(removed.name.size(), removed.sibling_name.size());

    const auto retained_count = entries_.size() - changes.removed.size();
    // Every remaining component lies on the single newly installed path.
    // An absent parent has no stored descendants to search or copy.
    for (; index < components.size(); ++index) {
        if (retained_count + changes.created.size() == limits_.max_nodes)
            throw std::length_error("layer tree node budget exceeded");
        const auto dot = spelling.find('.', offset);
        const auto requested = spelling.substr(offset, dot == spelling.npos ? dot : dot - offset);
        const bool target = index + 1 == components.size();
        const auto key = target && !retained_leaf.empty() ? retained_leaf : requested;
        std::string full = parent_name;
        if (parent != scene_root) full += '.';
        full += key;
        if (full.size() > limits_.max_name_bytes)
            throw std::length_error("retained layer path name budget exceeded");
        const auto& segment = components[index];
        const auto bytes = entry_bytes(full.size(), segment.identifier.size());
        if (bytes > limits_.max_metadata_bytes - edit.metadata_bytes_)
            throw std::length_error("layer tree metadata budget exceeded");
        if (edit.next_id_ == std::numeric_limits<SceneNodeId>::max())
            throw std::length_error("layer tree identity space exhausted");
        LayerTreeEntry entry{std::move(full), edit.next_id_, parent, segment.number,
                             target ? kind : LayerTreeKind::group,
                             target ? anchor : Point{}, segment.identifier, segment.kind};
        edit.additions_.emplace(entry.name, entry);
        changes.created.push_back(entry);
        edit.metadata_bytes_ += bytes;
        ++edit.next_id_;
        parent = entry.id;
        parent_name = entry.name;
        if (target) changes.leaf_id = entry.id;
        if (dot != spelling.npos) offset = dot + 1;
    }
    bind_placement(edit);
    return edit;
}

LayerTreeChanges LayerTree::stage_erase(std::string_view name) {
    auto edit = prepare_removal(name);
    if (!edit.empty()) {
        prepare_placement_commit(edit);
        if (!commit_placement(std::move(edit))) std::terminate();
    }
    return std::move(edit.result_.changes);
}

LayerTree::PlacementEdit LayerTree::prepare_removal(std::string_view name) {
    const auto path = LayerPath::parse(name, limits_);
    const auto existing = find_path(entries_, path);
    PlacementEdit edit;
    if (existing == entries_.end()) return edit;
    collect_removed(entries_, existing->second, edit.result_.changes, path.name());
    edit.metadata_bytes_ = metadata_bytes_;
    edit.next_id_ = next_id_;
    for (const auto& removed : edit.result_.changes.removed)
        edit.metadata_bytes_ -= entry_bytes(removed.name.size(), removed.sibling_name.size());
    bind_placement(edit);
    return edit;
}

void LayerTree::bind_placement(PlacementEdit& edit) {
    if (!portable_owner_) portable_owner_ = std::make_shared<const unsigned char>(0);
    edit.owner_ = portable_owner_;
    edit.revision_ = portable_revision_;
}
bool LayerTree::owns_placement(const PlacementEdit& edit) const noexcept {
    return edit.owner_ && edit.owner_ == portable_owner_ && edit.revision_ == portable_revision_;
}
bool LayerTree::shares_snapshot(const LayerTree& other) const noexcept {
    return entries_.shares(other.entries_) && next_id_ == other.next_id_
        && metadata_bytes_ == other.metadata_bytes_
        && limits_.max_nodes == other.limits_.max_nodes && limits_.max_depth == other.limits_.max_depth
        && limits_.max_name_bytes == other.limits_.max_name_bytes
        && limits_.max_metadata_bytes == other.limits_.max_metadata_bytes;
}
void LayerTree::apply_placement(EntryTable& storage, PlacementEdit& edit) noexcept {
    for (const auto& removed : edit.result_.changes.removed) {
        storage.names.add(removed.name);
        if (storage.rows.erase(removed.name) != 1) std::terminate();
    }
    for (const auto& created : edit.result_.changes.created) storage.names.add(created.name);
    storage.rows.merge(edit.additions_);
    if (!edit.additions_.empty()) std::terminate();
    storage.version = storage.family->next_version();
}
void LayerTree::prepare_placement_commit(PlacementEdit& edit) const {
    if (!owns_placement(edit) || edit.ready_)
        throw std::logic_error("layer placement preparation became stale");
    if (!entries_.unique()) {
        auto detached = entries_.detach();
        apply_placement(*detached, edit);
        edit.detached_ = std::move(detached);
    }
    edit.ready_ = true;
}
bool LayerTree::commit_placement(PlacementEdit&& edit) noexcept {
    if (!owns_placement(edit) || !edit.ready_ || (!edit.detached_ && !entries_.unique()))
        return false;
    if (edit.detached_) entries_.value_ = std::move(edit.detached_);
    else apply_placement(*entries_.value_, edit);
    metadata_bytes_ = edit.metadata_bytes_;
    next_id_ = edit.next_id_;
    advance_portable_revision();
    edit.owner_.reset();
    return true;
}

LayerTreeRenameChanges LayerTree::stage_rename(std::string_view name, std::string_view destination) {
    const auto source_path = LayerPath::parse(name, limits_);
    const auto source = find_path(entries_, source_path);
    if (source == entries_.end()) return {};
    if (destination.empty()) throw std::invalid_argument("lyrename destination must not be empty");
    const auto destination_path = LayerPath::parse(destination, limits_);
    if (name == destination) return {};

    LayerTreeRenameChanges result;
    collect_removed(entries_, source->second, result.moved, name);
    const auto source_name = source->second.name;
    SceneNodeId parent = scene_root;
    for (std::size_t index = 0; index < destination_path.components().size(); ++index) {
        const auto child = find_child(entries_, parent, destination_path.components()[index]);
        if (child == entries_.end()) break;
        const bool moved = std::find(result.moved.removed_ids.begin(), result.moved.removed_ids.end(),
                                     child->second.id) != result.moved.removed_ids.end();
        if (moved && (index + 1 != destination_path.components().size() || child->second.id != source->second.id))
            throw std::invalid_argument("lyrename destination is inside the moved subtree");
        if (index + 1 < destination_path.components().size() && child->second.kind != LayerTreeKind::group)
            throw std::invalid_argument("wrapped layer cannot be a path parent");
        parent = child->second.id;
    }
    const auto old_destination = find_path(entries_, destination_path);
    std::string leaf_key;
    if (old_destination != entries_.end() && old_destination->second.id != source->second.id)
        leaf_key = original_key(old_destination->second);

    LayerTree staged(*this);
    staged.stage_erase(name);
    result.replaced = staged.stage_erase(destination);
    parent = scene_root;
    std::string parent_name;
    std::size_t offset = 0;
    const auto& components = destination_path.components();
    for (std::size_t index = 0; index + 1 < components.size(); ++index) {
        const auto dot = destination_path.name().find('.', offset);
        const auto key = std::string_view(destination_path.name()).substr(offset, dot - offset);
        const auto existing = find_child(staged.entries_, parent, components[index]);
        if (existing != staged.entries_.end()) {
            if (existing->second.kind != LayerTreeKind::group)
                throw std::invalid_argument("wrapped layer cannot be a path parent");
            parent = existing->second.id;
            parent_name = existing->second.name;
        } else {
            if (staged.entries_.size() == limits_.max_nodes)
                throw std::length_error("layer tree node budget exceeded");
            std::string full = parent_name;
            if (parent != scene_root) full += '.';
            full += key;
            const auto bytes = entry_bytes(full.size(), components[index].identifier.size());
            if (full.size() > limits_.max_name_bytes || bytes > limits_.max_metadata_bytes - staged.metadata_bytes_)
                throw std::length_error("layer tree metadata budget exceeded");
            if (staged.next_id_ == std::numeric_limits<SceneNodeId>::max())
                throw std::length_error("layer tree identity space exhausted");
            LayerTreeEntry entry{std::move(full), staged.next_id_++, parent, components[index].number,
                                 LayerTreeKind::group, {}, components[index].identifier, components[index].kind};
            staged.metadata_bytes_ += bytes;
            staged.entries_.emplace(entry.name, entry);
            result.created_parents.push_back(entry);
            parent = entry.id;
            parent_name = entry.name;
        }
        offset = dot + 1;
    }
    if (leaf_key.empty()) leaf_key = destination_path.name().substr(offset);
    std::string target_name = parent_name;
    if (parent != scene_root) target_name += '.';
    target_name += leaf_key;
    result.rebound.reserve(result.moved.removed.size());
    for (const auto& old : result.moved.removed) {
        auto entry = old;
        entry.name = target_name + old.name.substr(source_name.size());
        (void)LayerPath::parse(entry.name, limits_);
        if (old.id == result.moved.remove_roots.front()) {
            entry.parent = parent;
            entry.sibling = components.back().number;
            entry.sibling_name = components.back().identifier;
            entry.sibling_kind = components.back().kind;
        }
        if (staged.entries_.size() == limits_.max_nodes)
            throw std::length_error("layer tree node budget exceeded");
        const auto bytes = entry_bytes(entry.name.size(), entry.sibling_name.size());
        if (bytes > limits_.max_metadata_bytes - staged.metadata_bytes_)
            throw std::length_error("layer tree metadata budget exceeded");
        if (!staged.entries_.emplace(entry.name, entry).second)
            throw std::logic_error("lyrename produced a duplicate retained name");
        staged.metadata_bytes_ += bytes;
        result.rebound.push_back(std::move(entry));
    }
    swap(staged);
    return result;
}

std::optional<RetainedLayerSubtree> LayerTree::extract_existing_subtree(std::string_view name) {
    const auto path = LayerPath::parse(name, limits_);
    const auto existing = find_path(entries_, path);
    if (existing == entries_.end()) return std::nullopt;

    LayerTreeChanges removed;
    collect_removed(entries_, existing->second, removed, path.name());
    std::optional<RetainedLayerSubtree> retained(std::in_place);
    retained->entries = std::move(removed.removed);
    retained->next_id = next_id_;
    const auto dot = existing->second.name.rfind('.');
    if (dot != std::string::npos)
        retained->parent = entries_.at(existing->second.name.substr(0, dot));

    // Detachment is metadata publication only. The coordinating owner retains
    // the real Scene nodes, events, text owners and timeline targets separately.
    LayerTree staged(*this);
    for (const auto& entry : retained->entries) {
        staged.metadata_bytes_ -= entry_bytes(entry.name.size(), entry.sibling_name.size());
        staged.entries_.erase(entry.name);
    }
    static_assert(std::is_nothrow_move_constructible_v<decltype(retained)>);
    swap(staged);
    return retained;
}

LayerTreeChanges LayerTree::restore_existing_subtree(const RetainedLayerSubtree& retained) {
    if (retained.entries.empty() || retained.next_id == scene_root)
        throw std::invalid_argument("retained layer subtree must contain issued identities");
    if (retained.entries.size() > limits_.max_nodes - entries_.size())
        throw std::length_error("retained layer subtree exceeds node budget");

    const auto validate_entry = [&](const LayerTreeEntry& entry) {
        const auto path = LayerPath::parse(entry.name, limits_);
        validate_kind(entry.kind);
        validate_anchor(entry.anchor);
        const auto& terminal = path.components().back();
        if (entry.id == scene_root || entry.id >= retained.next_id
            || entry.sibling_kind != terminal.kind || entry.sibling != terminal.number || entry.sibling_name != terminal.identifier)
            throw std::invalid_argument("invalid retained layer entry identity or sibling");
    };
    const auto& root = retained.entries.front();
    validate_entry(root);
    const auto root_dot = root.name.rfind('.');
    if (retained.parent) {
        const auto& parent = *retained.parent;
        validate_entry(parent);
        if (root_dot == std::string::npos || parent.kind != LayerTreeKind::group
            || root.parent != parent.id || parent.name != root.name.substr(0, root_dot))
            throw std::invalid_argument("invalid retained layer external parent");
        const auto actual_parent = find_path(entries_, LayerPath::parse(parent.name, limits_));
        if (actual_parent == entries_.end() || actual_parent->second.id != parent.id
            || actual_parent->second.kind != LayerTreeKind::group || actual_parent->second.name != parent.name)
            throw std::invalid_argument("retained layer original parent is no longer reachable");
    } else if (root_dot != std::string::npos || root.parent != scene_root) {
        throw std::invalid_argument("retained layer root lacks its original parent");
    }

    Entries captured;
    std::set<SceneNodeId> ids;
    std::size_t bytes = 0;
    const auto prefix = root.name + '.';
    for (const auto& entry : retained.entries) {
        validate_entry(entry);
        if ((entry.name != root.name && entry.name.compare(0, prefix.size(), prefix) != 0)
            || !captured.emplace(entry.name, entry).second || !ids.insert(entry.id).second
            || (retained.parent && entry.id == retained.parent->id))
            throw std::invalid_argument("retained layer entries do not form one unique subtree");
        const LayerPathSegment identity{entry.sibling, entry.sibling_name, entry.sibling_kind};
        if (find_child(entries_, entry.parent, identity) != entries_.end())
            throw std::invalid_argument("retained layer name is occupied");
        const auto duplicate = std::find_if(captured.begin(), captured.end(), [&](const auto& pair) {
            return pair.second.id != entry.id && pair.second.parent == entry.parent
                && pair.second.sibling_kind == entry.sibling_kind
                && pair.second.sibling == entry.sibling && pair.second.sibling_name == entry.sibling_name;
        });
        if (duplicate != captured.end())
            throw std::invalid_argument("retained layer sibling identity is duplicated");
        const auto charge = entry_bytes(entry.name.size(), entry.sibling_name.size());
        if (charge > limits_.max_metadata_bytes - metadata_bytes_ - bytes)
            throw std::length_error("retained layer subtree exceeds metadata budget");
        bytes += charge;
    }
    for (const auto& pair : entries_)
        if (ids.count(pair.second.id))
            throw std::invalid_argument("retained layer identity is occupied");
    for (const auto& entry : retained.entries) {
        if (entry.name == root.name) continue;
        const auto dot = entry.name.rfind('.');
        const auto parent = captured.find(std::string_view(entry.name).substr(0, dot));
        if (parent == captured.end() || parent->second.id != entry.parent
            || parent->second.kind != LayerTreeKind::group)
            throw std::invalid_argument("retained layer descendant lacks its exact group parent");
    }
    LayerTreeChanges ordered;
    collect_removed(captured, captured.at(root.name), ordered, root.name);
    if (ordered.removed.size() != retained.entries.size())
        throw std::invalid_argument("retained layer subtree is not fully reachable");
    for (std::size_t index = 0; index < retained.entries.size(); ++index)
        if (ordered.removed[index].id != retained.entries[index].id)
            throw std::invalid_argument("retained layer entries are not in sibling preorder");

    LayerTree staged(*this);
    for (const auto& entry : retained.entries)
        staged.entries_.emplace(entry.name, entry);
    staged.metadata_bytes_ += bytes;
    staged.next_id_ = std::max(staged.next_id_, retained.next_id);
    LayerTreeChanges changes;
    changes.created = std::move(ordered.removed);
    changes.leaf_id = root.id;
    static_assert(std::is_nothrow_move_constructible_v<LayerTreeChanges>);
    swap(staged);
    return changes;
}

void LayerTree::set_anchor(SceneNodeId id, Point anchor) {
    validate_anchor(anchor);
    for (const auto& entry : entries_) {
        if (entry.second.id != id) continue;
        const auto same=[](double a,double b) {
            return a==b && std::signbit(a)==std::signbit(b);
        };
        // A repeated assignment still advances preparation authority. It need
        // not allocate a second copy of unchanged path/anchor scalar values.
        if (!same(entry.second.anchor.x,anchor.x) || !same(entry.second.anchor.y,anchor.y))
            entries_.edit(entry.first).at(entry.first).anchor=anchor;
        advance_portable_revision();
        return;
    }
    throw std::invalid_argument("unknown layer tree node ID");
}
std::optional<LayerTreeEntry> LayerTree::lookup(std::string_view name) const {
    // Stored keys were validated on admission and every retained entry remains
    // reachable through its actual group ancestry. Exact spelling needs no new
    // parse/allocation; other numeric spellings retain typed path resolution.
    if (name.size()<=limits_.max_name_bytes) {
        const auto exact=entries_.find(name);
        if (exact!=entries_.end()) return exact->second;
    }
    const auto path = LayerPath::parse(name, limits_);
    const auto found = find_path(entries_, path);
    if (found == entries_.end()) return std::nullopt;
    return found->second;
}
const std::vector<const LayerTreeEntry*>& LayerTree::event_descendants(
        const LayerTreeEntry& root, EventBranch& branch) const {
    if (branch.table && branch.table == entries_.value_ && root.id == branch.parent)
        return branch.order;
    // CURRENT may still use the old spelling after a rename in NEXT.
    const auto& rows = entries();
    auto parent = rows.find(root.name);
    if (parent == rows.end() || parent->second.id != root.id) {
        parent = std::find_if(rows.begin(), rows.end(),
            [&](const auto& row) { return row.second.id == root.id; });
        if (parent == rows.end()) throw std::invalid_argument("unknown layer tree parent ID");
    }
    EventBranch result{entries_.value_, root.id, {}};
    // A descendant is always stored under its actual parent spelling. Keep
    // the original sibling comparator and last-child-first stack order.
    auto pending = child_entries(rows, root.id, parent->second.name + '.');
    while (!pending.empty()) {
        const auto* child = pending.back();
        pending.pop_back();
        result.order.push_back(child);
        if (child->kind == LayerTreeKind::group)
            append_children(rows, child->id, child->name + '.', pending);
    }
    branch = std::move(result);
    return branch.order;
}
std::vector<LayerTreeEntry> LayerTree::children(SceneNodeId parent) const {
    if (parent != scene_root) {
        const auto found = std::find_if(entries_.begin(), entries_.end(), [parent](const auto& entry) {
            return entry.second.id == parent;
        });
        if (found == entries_.end()) throw std::invalid_argument("unknown layer tree parent ID");
    }
    const auto ordered = child_entries(entries_, parent);
    std::vector<LayerTreeEntry> result;
    result.reserve(ordered.size());
    for (const auto* entry : ordered) result.push_back(*entry);
    return result;
}
} // namespace selenis
