// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "contracts.hpp"
#include "scene.hpp"
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace selenis {
struct LayerPathSegment {
    std::int32_t number = 0;
    std::string identifier;
    SiblingKeyKind kind = SiblingKeyKind::numeric;
};
struct LayerTreeLimits {
    std::size_t max_nodes = 4096;
    std::size_t max_depth = 64;
    std::size_t max_name_bytes = 767;
    // Logical map values and name bytes; excludes allocator overhead/transients.
    std::size_t max_metadata_bytes = 8 * 1024 * 1024;
};

class LayerPath final {
public:
    static LayerPath parse(std::string_view name, LayerTreeLimits limits = {});
    // Original spelling is retained; numeric identity admits leading zero and -0.
    const std::string& name() const noexcept { return name_; }
    const std::vector<std::int32_t>& segments() const; // Numeric-only compatibility accessor.
    const std::vector<LayerPathSegment>& components() const noexcept { return components_; }
private:
    LayerPath(std::string name, std::vector<std::int32_t> segments, std::vector<LayerPathSegment> components)
        : name_(std::move(name)), segments_(std::move(segments)), components_(std::move(components)) {}
    std::string name_;
    std::vector<std::int32_t> segments_;
    std::vector<LayerPathSegment> components_;
};

// Observed type distinction; these are not SceneNodeKind enum values.
enum class LayerTreeKind : unsigned { group = 0, wrapped = 1 };
struct LayerTreeEntry {
    std::string name;
    SceneNodeId id = scene_root;
    SceneNodeId parent = scene_root;
    std::int32_t sibling = 0; // Local SceneProperties::z, not a global path order.
    LayerTreeKind kind = LayerTreeKind::group;
    Point anchor;
    std::string sibling_name;
    SiblingKeyKind sibling_kind = SiblingKeyKind::numeric;
};
struct LayerTreeChanges {
    std::vector<SceneNodeId> remove_roots; // Zero or one for replace/erase.
    std::vector<LayerTreeEntry> removed; // Entire old subtree, numeric preorder.
    // Request prefix plus stored descendant keys, in the same order as removed.
    // These names are for command/history consumers, not object identity lookup.
    std::vector<std::string> removed_names;
    std::vector<SceneNodeId> removed_ids; // Same order as removed.
    std::vector<LayerTreeEntry> created; // New parents first, target last.
    SceneNodeId leaf_id = scene_root; // Fresh target for replace; zero for erase.
};
struct LayerTreeRenameChanges {
    LayerTreeChanges moved;
    LayerTreeChanges replaced;
    std::vector<LayerTreeEntry> created_parents;
    std::vector<LayerTreeEntry> rebound;
};
enum class LayerTreeReplaceOutcome { replaced, blocked_parent };
struct LayerTreeReplaceResult {
    LayerTreeReplaceOutcome outcome = LayerTreeReplaceOutcome::replaced;
    LayerTreeChanges changes;
    // Owning snapshot of the first wrapped strict ancestor; absent on replace.
    std::optional<LayerTreeEntry> blocked_parent;
};
// Value-only ownership transfer. Identity and path metadata survive temporary
// detachment; the Runtime is responsible for Scene and resource lifetimes.
struct RetainedLayerSubtree {
    std::vector<LayerTreeEntry> entries;
    std::optional<LayerTreeEntry> parent;
    SceneNodeId next_id = 1;
};

// Serial, copyable metadata value. No Scene, IO, Lua, input or history mutation.
// Runtime copies before IO and publishes only after its Scene edit commits.
class LayerTree final {
    struct EntryTable;
public:
    using Entries = std::map<std::string, LayerTreeEntry, std::less<>>;
    static constexpr std::size_t maximum_nodes = 4096;
    static constexpr std::size_t maximum_depth = 64;
    static constexpr std::size_t maximum_name_bytes = 767;
    static constexpr std::size_t maximum_metadata_bytes = 8 * 1024 * 1024;
    explicit LayerTree(LayerTreeLimits limits = {});
    LayerTree(const LayerTree&);
    LayerTree& operator=(const LayerTree&);
    LayerTree(LayerTree&&) noexcept;
    LayerTree& operator=(LayerTree&&) noexcept;

    // Direct replacement preserves the existing leaf key on an alias hit.
    // A public delete/create consumer erases first to adopt the request leaf key.
    // Strong metadata guarantee: error leaves entries, anchors and next_id intact.
    LayerTreeChanges stage_replace(std::string_view name, Point anchor = {},
                                   LayerTreeKind kind = LayerTreeKind::wrapped);
    // Native SetChild's type gate: a wrapped ancestor prevents attachment and
    // leaves every metadata value/high-water mark intact. Full path, kind and
    // anchor validation still applies. A native command consumer must prepare
    // its actual image first; blocked attachment is not an IO/error fallback.
    LayerTreeReplaceResult stage_replace_if_reachable(
        std::string_view name, Point anchor = {}, LayerTreeKind kind = LayerTreeKind::wrapped);
    LayerTreeChanges stage_erase(std::string_view name);

    class PlacementEdit {
    public:
        PlacementEdit(PlacementEdit&&) noexcept = default;
        PlacementEdit& operator=(PlacementEdit&&) noexcept = default;
        bool empty() const noexcept {
            return result_.changes.created.empty() && result_.changes.removed.empty();
        }
        const LayerTreeReplaceResult& result() const noexcept { return result_; }
    private:
        friend class LayerTree;
        PlacementEdit() = default;
        LayerTreeReplaceResult result_;
        Entries additions_;
        std::shared_ptr<EntryTable> detached_;
        std::shared_ptr<const unsigned char> owner_;
        std::uint64_t revision_ = 0;
        std::size_t metadata_bytes_ = 0;
        SceneNodeId next_id_ = 1;
        bool ready_ = false;
    };

    // The edit owns new entries and a removal list. The live tree remains
    // readable while Runtime stages the Scene, holders and listeners.
    PlacementEdit prepare_replacement(std::string_view name, Point anchor = {},
                                      LayerTreeKind kind = LayerTreeKind::wrapped);
    PlacementEdit prepare_removal(std::string_view name);
    // Allocate the shared snapshot's replacement, if needed, before the
    // joint nonthrowing commit. Publication cannot modify an old snapshot.
    void prepare_placement_commit(PlacementEdit& edit) const;
    bool commit_placement(PlacementEdit&& edit) noexcept;
    bool shares_snapshot(const LayerTree& other) const noexcept;
    // Preserves moved IDs; removed_names use the requested source spelling.
    // Destination replacement excludes the conceptually detached source.
    LayerTreeRenameChanges stage_rename(std::string_view name, std::string_view destination);
    std::optional<RetainedLayerSubtree> extract_existing_subtree(std::string_view name);
    // Restores the same IDs under the same surviving group parent. A distinct
    // name/ID occupant or invalid metadata rejects before changing this value.
    LayerTreeChanges restore_existing_subtree(const RetainedLayerSubtree& retained);
    void set_anchor(SceneNodeId id, Point anchor); // Existing wrapped node or group.
    std::optional<LayerTreeEntry> lookup(std::string_view name) const;
    std::vector<LayerTreeEntry> children(SceneNodeId parent = scene_root) const;
    const Entries& entries() const noexcept { return entries_.read(); }
    std::size_t size() const noexcept { return entries_.size(); }
    LayerTreeLimits limits() const noexcept { return limits_; }
    std::size_t metadata_bytes() const noexcept { return metadata_bytes_; }
    SceneNodeId next_id() const noexcept { return next_id_; }

    // Component policy only; not ownership validation or a Runtime checkpoint.
    void retain_id_high_water(const LayerTree& live) noexcept;
    void swap(LayerTree& other) noexcept;
    friend void swap(LayerTree& left, LayerTree& right) noexcept { left.swap(right); }
private:
    friend class Runtime;
    friend class PortableLayerTreeAccess;
    // Valid for one event command. Keep its immutable directory alive so
    // recording the same command for BOWS can consume the same ordered rows.
    struct EventBranch {
        std::shared_ptr<const EntryTable> table;
        SceneNodeId parent = scene_root;
        std::vector<const LayerTreeEntry*> order;
    };
    const std::vector<const LayerTreeEntry*>& event_descendants(
        const LayerTreeEntry& root, EventBranch& branch) const;
    void advance_portable_revision() noexcept;
    void bind_placement(PlacementEdit& edit);
    bool owns_placement(const PlacementEdit& edit) const noexcept;
    static void apply_placement(EntryTable& storage, PlacementEdit& edit) noexcept;
    LayerTreeLimits limits_;
    // Copies retain only serial path/anchor metadata. Mutation detaches
    // before writing; no Scene, event, source, Lua or callback owner is shared.
    class EntryValue {
    public:
        const Entries& read() const noexcept;
        operator const Entries&() const noexcept { return read(); }
        Entries& edit(std::string_view changed_name,bool copied_values=true);
        auto begin() const noexcept { return read().begin(); }
        auto end() const noexcept { return read().end(); }
        std::size_t size() const noexcept { return read().size(); }
        template<class Key> auto find(const Key& key) const { return read().find(key); }
        const LayerTreeEntry& at(const std::string& key) const { return read().at(key); }
        auto emplace(const std::string& key,const LayerTreeEntry& row) {
            return edit(key).emplace(key,row);
        }
        auto try_emplace(const std::string& key,LayerTreeEntry&& row) {
            return edit(key,false).try_emplace(key,std::move(row));
        }
        auto erase(const std::string& key) { return edit(key).erase(key); }
        bool unique() const noexcept { return value_ && value_.unique(); }
        bool shares(const EntryValue& other) const noexcept { return value_ == other.value_; }
        void clear() noexcept { value_.reset(); }
        void swap(EntryValue& other) noexcept { value_.swap(other.value_); }
    private:
        friend class LayerTree;
        std::shared_ptr<EntryTable> detach() const;
        std::shared_ptr<EntryTable> value_;
    };
    EntryValue entries_;
    std::size_t metadata_bytes_ = 0;
    SceneNodeId next_id_ = 1;
    // Lazy process-local preparation authority. Value copies never share it;
    // portable archives contain neither this owner nor its mutation revision.
    std::shared_ptr<const unsigned char> portable_owner_;
    std::uint64_t portable_revision_ = 0;
};
} // namespace selenis
