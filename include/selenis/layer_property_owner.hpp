// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "layer_transform.hpp"
#include "layer_shaders.hpp"
#include "scene.hpp"
#include <cstddef>
#include <cstdint>
#include <array>
#include <memory>
#include <functional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace selenis {
using LayerPropertyOwnerId = std::uint64_t;
class SurfaceSourceOwner; // The R module owns source identity, revision and edits.
class LayerGroupOwner;
class LayerEventHolder; // The U module owns callbacks, modes and interaction history.
class LayerAnimationState;
class EmoteSurface;
class LayerEmoteOwner;

// A query reports only an already published owning alias. Unsupported source
// kinds are distinct from a supported owner whose source/cache is empty.
enum class LayerSurfaceAvailability { unsupported, absent, available };
struct LayerSurfaceAlias {
    LayerSurfaceAvailability availability = LayerSurfaceAvailability::unsupported;
    // Legacy immutable backing is a pixel lease, not a mutable source handle.
    std::shared_ptr<const RgbaImage> image;
    std::shared_ptr<SurfaceSourceOwner> source_owner;
};
struct LayerPropertyValue {
    SceneNode node;
    LayerTransformState transform;
    LayerShaderBinding shader;
    std::uint32_t color_multiply = 0xffffffU;
    LayerSurfaceAlias surface;
    LayerSurfaceAlias cache;
    // All aliases of one property share this cell. Observation and prepared
    // geometry values retain it; only an actual property copy clones targets.
    std::shared_ptr<LayerEventHolder> event_state;
    // The animation cell owns timing/table state only, with no property
    // backlink. Each true property copy gets its own timing/table cell while
    // retaining the same actual mutable frame objects.
    std::shared_ptr<LayerAnimationState> animation_state;
    // The actual E-mote layer retains its Player/Surface with this property.
    // Old views and existing retirement tokens therefore keep the same owner;
    // Scene/DrawList pixel snapshots themselves retain only immutable pixels.
    std::shared_ptr<EmoteSurface> emote_surface;
    // A newly cloned Surface is cold even if the copied scalar descriptor
    // temporarily retains the old immutable pixels. Only this property's own
    // successful Display publication makes that clone projectable.
    bool emote_output_published = false;
    // Native PropertyHolder's backlink is not its property's owning reference.
    // Internal bank bindings keep this weak; a returned Group view can retain
    // the original Group separately without a Group->cell->Group self-cycle.
    std::weak_ptr<LayerGroupOwner> group_backlink;
};
// Actual SetSurface producer. Clears foreground mask/cache even for the same
// source identity; metadata can publish before the source editing token ends.
// Pixel sampling belongs to actual Scene flattening after completion.
LayerPropertyValue prepare_layer_property_surface(LayerPropertyValue value,
    std::shared_ptr<SurfaceSourceOwner> source);

// Serial owning alias to one property object, independent of a name, bank or
// Scene value snapshot. Removing a bank binding does not destroy a held view.
// Reads stay valid after owner retirement; new Runtime generations cannot use
// these views as mutation targets. No read draws, loads or samples a clock.
class LayerPropertyView final {
public:
    LayerPropertyView() = default;
    bool valid() const noexcept;
    LayerPropertyOwnerId identity() const noexcept;
    std::uint64_t generation() const noexcept;
    std::uint64_t revision() const noexcept;
    bool same_owner(const LayerPropertyView& other) const noexcept;
    LayerPropertyValue snapshot() const;
    // Pure call-only qualification of the existing immutable value. The pointer
    // must not escape across a property commit; keeping a view owns the cell,
    // not this particular old value. No snapshot/target allocation occurs.
    const LayerPropertyValue* value_readonly() const noexcept;
    // Counts leases of this exact cell; no snapshot, allocation or owner creation.
    std::size_t lease_count() const noexcept;
    LayerRenderStyle render_style() const;
    LayerTransformState transform() const;
    LayerSurfaceAlias surface() const;
    LayerSurfaceAlias cache() const;
    std::shared_ptr<LayerEventHolder> event_state() const;
    std::shared_ptr<LayerAnimationState> animation_state() const;
    std::shared_ptr<LayerGroupOwner> group_backlink() const;
private:
    friend class LayerPropertyOwners;
    friend class LayerPropertyBanks;
    friend class LayerGroupOwner;
    struct Data;
    std::shared_ptr<Data> data_;
    std::shared_ptr<LayerGroupOwner> group_lease_;
};
struct LayerPropertyWrite {
    LayerPropertyView owner;
    LayerPropertyValue value;
};
class LayerPropertyEdit final {
public:
    LayerPropertyEdit();
    ~LayerPropertyEdit();
    LayerPropertyEdit(LayerPropertyEdit&&) noexcept;
    LayerPropertyEdit& operator=(LayerPropertyEdit&&) noexcept;
    LayerPropertyEdit(const LayerPropertyEdit&) = delete;
    LayerPropertyEdit& operator=(const LayerPropertyEdit&) = delete;
    bool committed() const noexcept;
    // Call-only pointer into this token's actual prepared value. It has no
    // snapshot allocation, target clone, Source/pixel read or callback. Returns
    // nullptr after commit, when the inner value instead retains old state.
    const LayerPropertyValue* candidate(const LayerPropertyView&) const noexcept;
    // Releases prepared or replaced values and their resource leases. Destructors
    // may release external resource deleters; Runtime chooses its existing safe
    // retirement point. commit itself retains these old values in this token.
    void retire() noexcept;
private:
    friend class LayerPropertyOwners;
    struct Data;
    std::unique_ptr<Data> data_;
};
struct LayerPropertyOwnerLimits {
    std::size_t max_owners = 8192; // Includes owners retained only by old views.
    std::size_t max_metadata_bytes = 16 * 1024 * 1024;
};
struct LayerPropertyOwnerStats {
    std::size_t owner_count = 0;
    // Shared publication authority, live cells/values and actual weak registry capacity.
    std::size_t live_metadata_bytes = 0;
    // G publication tokens: unpublished new values or retained replaced values.
    std::size_t prepared_retired_metadata_bytes = 0;
    // Unique U holders, including their own prepared/retired event values.
    std::size_t event_metadata_bytes = 0;
    std::size_t animation_metadata_bytes = 0;
    std::size_t total_metadata_bytes = 0;
};

// Owns property identities and publication authority, not another Scene graph,
// scheduler or resource registry. Runtime supplies the actual bank bindings and
// validates its Scene/event/shader candidate before commit. The caller-provided
// generation is a project restore/reset boundary, not a native object address.
class LayerPropertyOwners final {
public:
    static constexpr std::size_t maximum_owners = 8192;
    explicit LayerPropertyOwners(std::uint64_t generation,
                                 LayerPropertyOwnerLimits limits = {});
    ~LayerPropertyOwners();
    LayerPropertyOwners(const LayerPropertyOwners&) = delete;
    LayerPropertyOwners& operator=(const LayerPropertyOwners&) = delete;
    // Uses the shared node/descriptor ingress checks. Runtime must additionally
    // validate graph/aggregate budgets and command transform consistency before
    // publishing its Scene candidate; this module does not replace those checks.
    LayerPropertyView create(LayerPropertyValue value);
    // For private slot reconstruction: the original cold descriptor keeps its
    // geometry/crop until restore_aliases installs its real loaded Surface.
    LayerPropertyView create_restored_emote_placeholder(LayerPropertyValue value);
    // A PropertyHolder copy has independent scalar storage. Its Group backlink
    // and children belong to the Group owner and must not be recreated here.
    LayerPropertyView copy_property(const LayerPropertyView& source);
    bool owns(const LayerPropertyView& view) const noexcept;
    LayerPropertyEdit prepare(std::vector<LayerPropertyWrite> writes) const;
    LayerPropertyEdit attach_restored_animation(std::vector<LayerPropertyWrite> writes) const;
    bool can_commit(const LayerPropertyEdit& edit) const noexcept;
    bool commit(LayerPropertyEdit&& edit) noexcept;
    LayerPropertyEdit stage_rollback() const;
    void rollback(LayerPropertyEdit&& state) noexcept;
    std::uint64_t generation() const noexcept;
    // Pure declared-capacity accounting. Does not allocate, create owners or
    // charge source pixels already owned by the R resource budget.
    LayerPropertyOwnerStats stats() const;
    // Proves the requested declared metadata budget using an exact observation
    // plus an upper allocation-growth bound, or recomputes exact stats. Mutable
    // animation owners always take the exact path. Never a resource admission.
    bool metadata_within_budget(std::size_t maximum) const;
    bool has_live_emote_payload() const noexcept;
    // Changes on creation, published owned values and attempted true property
    // copies (a caller may already have selected NEXT before copying fails).
    // Event/animation payloads and cache contents remain independently mutable.
    OwnedMetadataVersion owned_value_version() const noexcept;
private:
    friend class LayerEmoteOwner;
    friend class TextGlyphOwner;
    friend class OwnedTextTimeline;
    void mark_text_glyph(const LayerPropertyView& cell) noexcept;
    std::uint64_t glyph_revision() const noexcept;
    LayerPropertyView create_impl(LayerPropertyValue value, bool unbound_cold);
    LayerPropertyView copy_emote_property(const LayerPropertyView& source,
        const std::function<std::shared_ptr<EmoteSurface>()>& clone_surface);
    LayerPropertyView copy_property_impl(const LayerPropertyView& source,
        const std::function<std::shared_ptr<EmoteSurface>()>& clone_surface);
    LayerPropertyEdit prepare_emote_display(LayerPropertyWrite write) const;
    LayerPropertyEdit attach_restored_emote(std::vector<LayerPropertyWrite> writes) const;
    enum class EmoteEdit { ordinary, display, restore, restore_animation };
    LayerPropertyEdit prepare_impl(std::vector<LayerPropertyWrite> writes,
        EmoteEdit kind) const;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
// Property bank selection only; Runtime/Group keeps its existing child trees.
// Value assignment copies these bindings, sharing the same property objects.
// A first writable fork changes the next index before copy_property can throw,
// matching the pinned 0x639804 ordering. This is not an atomic bank operation.
class LayerPropertyBanks final {
public:
    explicit LayerPropertyBanks(LayerPropertyView initial, bool current_only = false);
    // Importer supplies already constructed same-authority cells. No value
    // replay, target/property clone or inferred Scene relationship is allowed.
    static LayerPropertyBanks from_aliases(LayerPropertyView current,
        LayerPropertyView next, bool current_only = false);
    LayerPropertyView current() const noexcept;
    LayerPropertyView next_readonly() const noexcept;
    LayerPropertyView next_writable(LayerPropertyOwners& owners);
    // A real subtype may clone its Player/Surface in addition to the property.
    // Keep the common bank selection and failed-fork ordering in one place.
    template<class Copier>
    LayerPropertyView next_writable(LayerPropertyOwners& owners, Copier&& copy) {
        if (!owners.owns(current()))
            throw std::invalid_argument("writable property bank requires its original generation");
        if (current_only_) return current();
        if (current_ == next_) {
            next_ = current_ == 0 ? 1 : 0;
            auto copied = std::forward<Copier>(copy)(current());
            if (!owners.owns(copied) || copied.same_owner(current()))
                throw std::logic_error("actual subtype copy must produce a distinct same-authority property");
            properties_[next_] = std::move(copied);
        }
        return next_readonly();
    }
    // The returned old binding keeps resource retirement out of this publication
    // call; Runtime releases it at the same safe point as other old owners.
    LayerPropertyView publish_next() noexcept;
    bool distinct() const noexcept;
    bool current_only() const noexcept;
    // True when a previously issued view still retains a selected or inactive
    // cell outside these banks. Used only at the existing retirement safe point.
    bool has_external_leases() const noexcept;
private:
    friend class LayerGroupOwner;
    friend class ActualLayerBinding;
    std::array<LayerPropertyView, 2> properties_;
    unsigned current_ = 0, next_ = 0;
    bool current_only_ = false;
};
} // namespace selenis
