// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/commands.hpp"
#include "selenis/contracts.hpp"
#include "selenis/scene.hpp"
#include "selenis/layer_event_owner.hpp"
#include <array>
#include <cstddef>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace selenis {
std::optional<LayerEventType> parse_layer_event_type(std::string_view text) noexcept;
std::optional<LayerEventMode> parse_layer_event_mode(std::string_view text) noexcept;
bool layer_event_penetration(LayerEventType type, std::optional<std::string_view> value);

struct LayerEventRegistryLimits {
    std::size_t max_nodes = 4096;
    std::size_t max_payload_bytes = 4 * 1024 * 1024;
};
struct LayerEventWriteContext {
    // Outer wrapped type enables after init/reset; forwarded group writes preserve mode.
    bool enable_after_listener_write = true;
    bool visible = true;
    // Owner samples only when needs_rollout_seed requests a hit before this write.
    std::optional<bool> current_hit;
};
struct LayerEventNodeSnapshot {
    SceneNodeId node = scene_root;
    std::array<std::optional<OwnedLayerListener>, 6> callbacks;
    LayerEventNodeState state;
};
struct LayerEventRegistrySnapshot {
    std::vector<LayerEventNodeSnapshot> nodes; // Sorted, unique live identities.
};
class LayerEventRegistryEdit final {
public:
    LayerEventRegistryEdit();
    ~LayerEventRegistryEdit();
    LayerEventRegistryEdit(const LayerEventRegistryEdit&) = delete;
    LayerEventRegistryEdit& operator=(const LayerEventRegistryEdit&) = delete;
    LayerEventRegistryEdit(LayerEventRegistryEdit&&) noexcept;
    LayerEventRegistryEdit& operator=(LayerEventRegistryEdit&&) noexcept;
    bool committed() const noexcept;
    void retire() noexcept;
    std::size_t metadata_bytes() const noexcept;
    std::size_t preparation_peak_bytes() const noexcept;
private:
    friend class LayerEventRegistry;
    struct Data;
    std::shared_ptr<Data> data_;
};

// Serial owning state, with no Scene traversal, hit testing, Lua or dispatch.
// Nodes bind actual property event cells; no drag/hit state is node-local.
// Copy construction creates an isolated project overlay, not native target copy.
// Candidate publication requires prepare_publication/commit_publication before
// swapping its node bindings. swap alone never publishes shared event cells.
class LayerEventRegistry final {
public:
    static constexpr unsigned types = 6;
    static constexpr std::size_t maximum_nodes = 4096;
    static constexpr std::size_t maximum_payload_bytes = 4 * 1024 * 1024;
    explicit LayerEventRegistry(LayerEventRegistryLimits limits = {});
    LayerEventRegistry(const LayerEventRegistry&);
    LayerEventRegistry& operator=(const LayerEventRegistry&);
    LayerEventRegistry(LayerEventRegistry&&) noexcept;
    LayerEventRegistry& operator=(LayerEventRegistry&&) noexcept;
    void swap(LayerEventRegistry& other) noexcept;
    void copy_bindings_for_rollback(const LayerEventRegistry& source);
    friend void swap(LayerEventRegistry& left, LayerEventRegistry& right) noexcept { left.swap(right); }

    // Legacy independent default owner. Actual property consumers use bind().
    // Cell allocation is fallible; invalid/duplicate/full identities return false.
    bool attach(SceneNodeId node);
    bool bind(SceneNodeId node, std::shared_ptr<LayerEventHolder> holder);
    // Read/Scene staging retains the source property cell without target copies.
    bool share_node_from(SceneNodeId node, const LayerEventRegistry& source);
    std::shared_ptr<LayerEventHolder> holder(SceneNodeId node) const noexcept;
    // Identity comparison only. Valid during a pure call with no registry edits.
    const LayerEventHolder* holder_identity(SceneNodeId node) const noexcept;
    bool staged() const noexcept { return staged_; }
    // Node -> holder bindings only, independent of listener/mode/history writes.
    // Staging copies retain the same version until their bindings diverge.
    OwnedMetadataVersion binding_version() const noexcept;
    LayerEventRegistryEdit prepare_publication();
    bool can_commit_publication(const LayerEventRegistryEdit& edit) const noexcept;
    bool commit_publication(LayerEventRegistryEdit&& edit) noexcept;
    // All participant registries remain alive and unmoved until commit. Equal
    // writes to one cell merge; conflicting overlays reject before publication.
    // The returned token retains old captures after the participants move/swap.
    static LayerEventRegistryEdit prepare_publications(const std::vector<LayerEventRegistry*>& registries,
        std::size_t maximum_metadata_bytes = 64 * 1024 * 1024);
    static bool can_commit_publications(const LayerEventRegistryEdit& edit) noexcept;
    static bool commit_publications(LayerEventRegistryEdit&& edit) noexcept;
    // Called at the embedding's existing post-SlotExecution safe point. Old
    // captures from ordinary writes are never destroyed inside target copying.
    void retire_edits() noexcept;
    void erase_nodes(const std::vector<SceneNodeId>& nodes) noexcept;
    void clear() noexcept; // Retains reserved storage for later attachments.
    bool contains(SceneNodeId node) const noexcept;
    std::size_t node_count() const noexcept { return nodes_.size(); }
    std::size_t callback_count() const noexcept;
    std::size_t byte_count() const noexcept;
    // Own descriptor/vector storage, excluding property holder values/captures.
    std::size_t metadata_bytes() const noexcept;
    LayerEventRegistrySnapshot snapshot() const;
    // Exact owned listeners, including disabled slots; no registration replay.
    // Scene identity remapping is the embedding's separate responsibility.
    void restore_snapshot(const LayerEventRegistrySnapshot& snapshot);
    bool has_active_dragging() const noexcept;
    bool has_generic_callbacks() const noexcept;
    // Project boundary: user target copy/retirement cannot mutate this registry
    // recursively. Throwing mutation entries reject; noexcept attach/mode/erase
    // entries report false or leave state untouched while this flag is set.
    bool mutation_active() const noexcept { return mutating_; }

    // Deep-copy the same identity's complete entry, inserting or replacing only that node.
    // Missing source returns false; capacity/payload limits throw length_error.
    // Allocation/limit failures preserve this registry, including its limits; self-copy is safe.
    bool copy_node_from(SceneNodeId node, const LayerEventRegistry& source);

    // False for missing identity or unknown/missing exact type/mode, with no mutation.
    // Init owns the full final ScriptTag. Validation/allocation failures preserve live state.
    bool apply(SceneNodeId node, const ScriptTag& tag, LayerEventWriteContext context = {});
    // Generic leaf: modes are preserved, invalid enum/missing owner is a no-write
    // failure, and first-rollout cached-hit publication precedes target copying.
    bool set_listener(SceneNodeId node, LayerEventType type, const OwnedEventCallback& callback,
                      bool penetration = false, LayerEventWriteContext context = {});
    // Stored callback copy even when this event mode is disabled.
    std::optional<OwnedLayerListener> copy_listener(SceneNodeId node, LayerEventType type) const;
    bool set_mode(SceneNodeId node, LayerEventType type, bool enabled);
    bool needs_rollout_seed(SceneNodeId node, LayerEventType type, bool visible) const;
    bool needs_visibility_seed(SceneNodeId node, bool was_visible, bool visible) const noexcept;
    void visibility_changed(SceneNodeId node, bool was_visible, bool visible,
                            std::optional<bool> current_hit = {});

    std::optional<LayerEventNodeState> state(SceneNodeId node) const noexcept;
    // Own copy at emission time; reacquire each subsequent slot after caller dispatch.
    std::optional<OwnedLayerListener> copy_enabled_listener(SceneNodeId node, LayerEventType type) const;
    bool producer_active(SceneNodeId node) const noexcept;
    // Missing identity returns false; no allocation, insertion or history/origin reset.
    bool set_previous_hit(SceneNodeId node, bool hit);
    bool set_draggable(SceneNodeId node, bool enabled);
    // Owner calls after dragin dispatch and fresh position sampling; no BeginDrag producer here.
    void record_drag_origin(SceneNodeId node, Point pointer, Point layer_position);
    void clear_drag_origin(SceneNodeId node); // Resets pointer sentinel, retains layer_start.

private:
    friend class Runtime;
    // The serial caller keeps every staging bank intact through both
    // commit checks. This overload can use those banks as the observation
    // leases for a publication that does not replace any holder value.
    static LayerEventRegistryEdit prepare_publications(const std::vector<LayerEventRegistry*>&,
        std::size_t maximum_metadata, bool serial_candidates);
    bool can_stage_publication_subset(const LayerEventRegistry* next, std::size_t available_metadata,
        std::size_t listener_bytes_per_bank = 64 * 1024) const noexcept;
    LayerEventRegistry stage_publication_subset(SceneNodeId target) const;
    LayerEventRegistry stage_mode_subset(std::vector<const LayerEventHolder*> targets) const;
    bool bind_position_owner(SceneNodeId node,std::shared_ptr<LayerEventHolder> owner);
    // A bit certifies one exact placement ID and the same holder in both
    // rosters. A colliding or unrecorded block takes the ordinary lookup.
    struct RefreshBindings {
        struct Word { SceneNodeId block=0; std::uint64_t bits=0; };
        std::array<Word,64> words{};
        OwnedMetadataVersion pending, current;
        bool contains(SceneNodeId id) const noexcept {
            const auto block=id/64;
            const auto& word=words[block%words.size()];
            return word.block==block && (word.bits & (std::uint64_t{1}<<(id%64)));
        }
    };
    static std::uint64_t capture_refresh_stamp(const LayerEventRegistry& published) noexcept;
    bool prepare_refresh_bindings(const LayerEventRegistry& current,RefreshBindings& cache,
                                  std::uint64_t stamp) const noexcept;
    bool share_during_refresh(SceneNodeId id,const LayerEventRegistry& current,
                              const RefreshBindings& cache,std::uint64_t& stamp);
    struct Identity {
        SceneNodeId prefix_end=0;
        std::uint64_t prefix_revision=1;
    };
    OwnedMetadataVersion prefix_version(SceneNodeId end) const noexcept;
    void mark_binding_change(SceneNodeId first) noexcept;
    struct BindingAuthority;
    LayerEventRegistry(LayerEventRegistryLimits,std::shared_ptr<BindingAuthority>);
    std::uint64_t next_binding_revision() noexcept;
    struct Entry {
        std::shared_ptr<LayerEventHolder> holder;
        std::shared_ptr<const LayerEventValue> overlay;
        std::uint64_t revision = 0;
        bool changed = false;
    };
    using Node = std::pair<SceneNodeId, Entry>;
    // Local placements change membership without editing listener values.
    // The old holder and any replacement storage remain owned until commit.
    struct EmptyRosterEdit {
        EmptyRosterEdit() = default;
        EmptyRosterEdit(EmptyRosterEdit&&) noexcept = default;
        EmptyRosterEdit& operator=(EmptyRosterEdit&&) noexcept = default;
        const LayerEventRegistry* registry = nullptr;
        std::shared_ptr<Identity> identity;
        std::uint64_t revision = 0;
        std::uint64_t snapshot_stamp = 0;
        SceneNodeId removed = scene_root;
        std::size_t append_count = 0;
        std::shared_ptr<LayerEventHolder> removed_holder;
        std::vector<Node> appended;
        std::vector<Node> storage;
        bool replace_storage = false;
        SceneNodeId replacement_id() const noexcept {
            return appended.empty() ? scene_root : appended.front().first;
        }
    };
    std::optional<EmptyRosterEdit> prepare_empty_roster_change(SceneNodeId removed, std::size_t append_count,
        std::size_t available_metadata, const LayerEventRegistry* unchanged_current = nullptr) const;
    std::optional<EmptyRosterEdit> stage_empty_roster_edit(const std::vector<SceneNodeId>& removed,
        SceneNodeId added, std::size_t available_metadata) const;
    bool fill_empty_roster_append(EmptyRosterEdit&, const LayerEventRegistry& additions) const noexcept;
    bool can_commit_empty_roster_edit(const EmptyRosterEdit& edit) const noexcept;
    void commit_empty_roster_edit(EmptyRosterEdit& edit) noexcept;
    std::vector<Node>::iterator find_node(SceneNodeId node) noexcept;
    std::vector<Node>::const_iterator find_node(SceneNodeId node) const noexcept;
    Entry& require_node(SceneNodeId node);
    const std::shared_ptr<const LayerEventValue>& read(const Entry& entry) const noexcept;
    void write(Entry& entry, LayerEventValue value);
    std::size_t budget(const Entry* replacing = nullptr,
                const LayerEventValue* replacement = nullptr) const;
    LayerEventRegistryLimits limits_;
    std::vector<Node> nodes_;
    std::vector<LayerEventEdit> retired_;
    std::shared_ptr<Identity> identity_ = std::make_shared<Identity>();
    std::shared_ptr<BindingAuthority> binding_authority_;
    std::uint64_t binding_revision_ = 1;
    std::uint64_t revision_ = 1;
    // Only staged overlays own immutable selected values. A live registry can
    // change through another holder alias and always observes those values.
    mutable std::size_t overlay_payload_bytes_ = 0;
    mutable bool overlay_payload_valid_ = false;
    bool staged_ = false;
    mutable bool mutating_ = false; // Logical target-copy lease also guards const getters.
};

// Runtime owns these Stage bits. Suppression precedes gate testing/writing.
// Penetration bypasses both click/rollover operations. Invalid type returns false.
bool admit_layer_listener(std::array<bool, 2>& once, LayerEventType type,
                          bool penetration, bool suppressed) noexcept;
} // namespace selenis
