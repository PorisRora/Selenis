// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "layer_property_owner.hpp"
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace selenis {
// The real image/solid frame keeps its input geometry alongside its property.
// An Animation frame must not discard it when its temporary creation Scene is
// retired. Shader/transform/source state stays in the actual property owner;
// this fixed-size value retains only the additional leaf input configuration.
struct LayerLeafInteraction {
    std::uint32_t threshold = 0;
    std::array<float, 4> drag_area{};
    unsigned surface_width = 0, surface_height = 0;
    std::optional<std::uint8_t> filled_alpha;
};
struct LayerChildExecutionContext {
    Affine2D incoming;
    float alpha = 1;
    std::uint32_t common_now = 0;
    // The embedding owns input sampling, callback gates, protected Lua entry
    // and old-value retirement. The receiver here is the actual frame property,
    // never a fabricated Scene ID or a detached copy of its event holder.
    std::function<void(const LayerPropertyView&, const LayerLeafInteraction&,
                       Affine2D, float)> consume_leaf;
};
// One actual Display visit, distinct from cached projection/query. The caller
// selects CURRENT/NEXT and decides whether that target is really redrawn.
// This value is the incoming DisplayObject alpha, before the selected object's
// opacity. Frame clip, viewport coverage and texture alpha are not this gate.
struct LayerDisplayContext {
    float alpha = 1;
};
// Finite ordinary ExecuteOrDisplay gate (Android ARM64 Rev3294). A returned
// value is the separately rounded effective alpha passed to DisplayInner.
std::optional<float> layer_display_alpha(const LayerPropertyValue&, LayerDisplayContext);
// Retained rendering service identity; no platform/context behavior is inferred
// from keeping this lease alive. GPU reset subscriptions use a separate typed
// service below, supplied by an actual renderer owner.
class LayerRendererOwner {
public:
    virtual ~LayerRendererOwner() = default;
};
// Actual mutable child object references. Membership containers are independent
// of these children and of a Scene projection. UI/Animation can provide their
// real owners through this interface instead of copied property snapshots.
class LayerOwnedChild {
public:
    virtual ~LayerOwnedChild() = default;
    virtual const void* identity() const noexcept = 0;
    // Type-specific default/copy construction. Owners without a proven actual
    // constructor/service factory report unsupported rather than clone a DTO.
    virtual std::shared_ptr<LayerOwnedChild> clone_owner(bool copy_state) const;
    virtual LayerPropertyView property(bool pending) const = 0;
    virtual void execute(const LayerChildExecutionContext&) const;
    virtual void project(Scene& destination, SceneNodeId parent,
                         SceneNodeId& next_id, bool pending) const = 0;
    // Explicit producer-capable projection. A successful visit captures its
    // own immutable output in destination before a shared producer is visited
    // again. Cached project/Scene flatten/screenshot never call this method.
    // Unsupported subtype dispatch fails rather than silently omitting work.
    virtual void display_project(Scene&, SceneNodeId parent, SceneNodeId& next_id,
                                 bool pending, LayerDisplayContext = {}) const;
};
class LayerPropertyChild final : public LayerOwnedChild {
public:
    explicit LayerPropertyChild(LayerPropertyBanks banks, LayerLeafInteraction interaction = {});
    const void* identity() const noexcept override;
    LayerPropertyView property(bool pending) const override;
    void execute(const LayerChildExecutionContext&) const override;
    void project(Scene&, SceneNodeId parent, SceneNodeId& next_id, bool pending) const override;
    void display_project(Scene&, SceneNodeId, SceneNodeId&, bool,
                         LayerDisplayContext = {}) const override;
    LayerPropertyBanks& banks() noexcept;
    const LayerLeafInteraction& interaction() const noexcept;
private:
    LayerPropertyBanks banks_;
    LayerLeafInteraction interaction_;
};
class LayerAnimationOwner final : public LayerOwnedChild {
public:
    static std::shared_ptr<LayerAnimationOwner> create(std::shared_ptr<LayerPropertyOwners> properties);
    const void* identity() const noexcept override;
    std::shared_ptr<LayerOwnedChild> clone_owner(bool copy_state) const override;
    LayerPropertyView property(bool pending) const override;
    void project(Scene&, SceneNodeId parent, SceneNodeId& next_id, bool pending) const override;
private:
    explicit LayerAnimationOwner(std::shared_ptr<LayerPropertyOwners> properties);
    std::shared_ptr<LayerPropertyOwners> properties_;
    LayerPropertyView property_;
};
class LayerGpuOwner;
class LayerGpuResetServices;
struct LayerGroupFactory {
    std::shared_ptr<LayerPropertyOwners> properties;
    std::shared_ptr<LayerRendererOwner> renderer;
    // Called by each fresh construction, including false/true Clone before
    // assignment. The owning encoding module supplies its real default value.
    std::function<std::uint32_t()> default_charset;
    // The actual factory declares its retained callback target payload; this
    // does not guess arbitrary std::function allocations or allocator overhead.
    std::size_t default_charset_metadata_bytes = 0;
    // Optional real GPU service. A CPU-only factory never creates GPU receivers.
    std::shared_ptr<LayerGpuResetServices> gpu_renderer;
};
struct LayerGroupMetadata {
    bool wrapped = false;
    bool intermediate_enabled = false;
    unsigned intermediate_format = 2;
    std::uint32_t charset = 0;
    LayerSurfaceAlias current_intermediate;
    LayerSurfaceAlias next_intermediate;
};
class LayerGroupOwner;
class LayerGroupSurfaceEdit final {
public:
    const LayerPropertyValue* candidate(bool pending) const noexcept;
    LayerGroupSurfaceEdit();
    ~LayerGroupSurfaceEdit();
    LayerGroupSurfaceEdit(LayerGroupSurfaceEdit&&) noexcept;
    LayerGroupSurfaceEdit& operator=(LayerGroupSurfaceEdit&&) noexcept;
    LayerGroupSurfaceEdit(const LayerGroupSurfaceEdit&) = delete;
    LayerGroupSurfaceEdit& operator=(const LayerGroupSurfaceEdit&) = delete;
    std::size_t declared_metadata_bytes() const noexcept;
    bool committed() const noexcept;
    void retire() noexcept;
private:
    friend class LayerGroupOwner;
    struct Data;
    std::unique_ptr<Data> data_;
};
class LayerGroupPublication final {
public:
    LayerGroupPublication();
    ~LayerGroupPublication();
    LayerGroupPublication(LayerGroupPublication&&) noexcept;
    LayerGroupPublication& operator=(LayerGroupPublication&&) noexcept;
    LayerGroupPublication(const LayerGroupPublication&) = delete;
    LayerGroupPublication& operator=(const LayerGroupPublication&) = delete;
    std::size_t declared_metadata_bytes() const noexcept;
    bool committed() const noexcept;
    void retire() noexcept;
private:
    friend class LayerGroupOwner;
    struct Data;
    std::unique_ptr<Data> data_;
};
// One token per actual render Group; optional updates merge CURRENT/NEXT.
// nullopt leaves a phase alone, absent explicitly clears it. Source pixels and
// revisions stay in R; this token retains the actual old warm aliases.
class LayerGroupWarmEdit final {
public:
    LayerGroupWarmEdit();
    ~LayerGroupWarmEdit();
    LayerGroupWarmEdit(LayerGroupWarmEdit&&) noexcept;
    LayerGroupWarmEdit& operator=(LayerGroupWarmEdit&&) noexcept;
    LayerGroupWarmEdit(const LayerGroupWarmEdit&) = delete;
    LayerGroupWarmEdit& operator=(const LayerGroupWarmEdit&) = delete;
    static std::size_t preparation_metadata_bytes() noexcept;
    const LayerSurfaceAlias* candidate(bool pending) const noexcept;
    const LayerSurfaceAlias* previous(bool pending) const noexcept;
    bool committed() const noexcept;
    void retire() noexcept;
private:
    friend class LayerGroupOwner;
    struct Data;
    std::unique_ptr<Data> data_;
};
// Atomic membership/wrapper metadata publication for the real Runtime assembler.
// Property cells/events are prepared in its SAME outer publication token.
class LayerGroupBindingsEdit final {
public:
    LayerGroupBindingsEdit();
    ~LayerGroupBindingsEdit();
    LayerGroupBindingsEdit(LayerGroupBindingsEdit&&) noexcept;
    LayerGroupBindingsEdit& operator=(LayerGroupBindingsEdit&&) noexcept;
    LayerGroupBindingsEdit(const LayerGroupBindingsEdit&)=delete;
    LayerGroupBindingsEdit& operator=(const LayerGroupBindingsEdit&)=delete;
    std::size_t declared_metadata_bytes() const;
    bool committed() const noexcept;
private:
    friend class LayerGroupOwner;
    struct Data;
    std::unique_ptr<Data> data_;
};
class LayerGroupAssignEdit final {
public:
    LayerGroupAssignEdit();
    ~LayerGroupAssignEdit();
    LayerGroupAssignEdit(LayerGroupAssignEdit&&) noexcept;
    LayerGroupAssignEdit& operator=(LayerGroupAssignEdit&&) noexcept;
    LayerGroupAssignEdit(const LayerGroupAssignEdit&)=delete;
    LayerGroupAssignEdit& operator=(const LayerGroupAssignEdit&)=delete;
    std::size_t declared_metadata_bytes() const;
    LayerPropertyView candidate(bool pending) const noexcept;
    void retire() noexcept;
private:
    friend class LayerGroupOwner;
    struct Data;
    std::unique_ptr<Data> data_;
};
class LayerGroupOwner final : public LayerOwnedChild,
                              public std::enable_shared_from_this<LayerGroupOwner> {
public:
    using Children = std::map<std::string, std::shared_ptr<LayerOwnedChild>, std::less<>>;
    static std::shared_ptr<LayerGroupOwner> create(LayerGroupFactory factory);
    ~LayerGroupOwner();
    std::shared_ptr<LayerGroupOwner> clone(bool copy_state) const;
    std::shared_ptr<LayerOwnedChild> clone_owner(bool copy_state) const override;
    // True Group assignment shares actual property and child owners. Replacing
    // independent membership/scalars does not invoke child/property Clone.
    void assign_from(const LayerGroupOwner& source);
    LayerGroupAssignEdit prepare_assignment(const LayerGroupOwner& source);
    bool can_commit_assignment(const LayerGroupAssignEdit&) const noexcept;
    bool commit_assignment(LayerGroupAssignEdit&&) noexcept;
    const void* identity() const noexcept override;
    LayerPropertyView property(bool pending) const override;
    LayerPropertyView writable_property();
    LayerPropertyView clone_property(bool copy_state);
    // Fresh/unpublished factory initialization only. Explicit membership
    // sharing preserves both selected containers without copying child owners.
    void initialize_isolated_aliases(LayerPropertyView current,LayerPropertyView next,
        Children current_members,Children next_members,LayerGroupMetadata metadata,
        bool shared_membership,
        std::optional<std::array<std::shared_ptr<LayerGpuOwner>,2>> restored_intermediate = {});
    // Canonical self-Group activation uses genuine existing cells and the
    // matching prepared property token. Existing values remain unchanged until
    // the Runtime's outer joint commit; this fresh wrapper is unpublished.
    void initialize_prepared_aliases(LayerPropertyView current,LayerPropertyView next,
        Children current_members,Children next_members,LayerGroupMetadata metadata,
        bool shared_membership,const LayerPropertyEdit& properties);
    LayerGroupBindingsEdit prepare_bindings(Children current,Children next,
        LayerGroupMetadata metadata,bool shared_membership) const;
    bool can_commit_bindings(const LayerGroupBindingsEdit&) const noexcept;
    bool commit_bindings(LayerGroupBindingsEdit&&) noexcept;
    LayerGroupBindingsEdit stage_rollback() const;
    void rollback(LayerGroupBindingsEdit&& state) noexcept;
    bool has_external_property_leases() const noexcept;
    const Children& named_children(bool pending = false) const noexcept;
    // Borrow both physical containers, including an unselected retired slot.
    template<class Visitor> void for_each_retained_child(Visitor&& visitor) const {
        for(const auto& bank:child_banks_)for(const auto& member:bank)visitor(member.second);
    }
    static std::size_t declared_membership_bytes(const Children&,const Children&);
    static std::size_t binding_validation_metadata_bytes() noexcept;
    std::size_t declared_owned_metadata_bytes() const;
    LayerGroupMetadata metadata() const;
    std::shared_ptr<LayerGpuOwner> intermediate_layer(bool pending = false) const noexcept;
    void set_metadata(LayerGroupMetadata metadata);
    // SetSurface changes the existing CURRENT property, and distinct NEXT,
    // without a fork. PropertyHolder remains a Group and preserves its backlink,
    // children, dimensions, crop and wrapper intermediate aliases. The token
    // keeps replaced masks/cache/source leases until the caller's safe point.
    LayerGroupSurfaceEdit prepare_surface(std::shared_ptr<SurfaceSourceOwner> source) const;
    bool can_commit_surface(const LayerGroupSurfaceEdit&) const noexcept;
    bool commit_surface(LayerGroupSurfaceEdit&&) noexcept;
    // Local GoNext publication only. The actual caller first publishes each
    // selected NEXT child recursively, then prepares/commits this parent. Old
    // CURRENT property/membership/warm source survive in the returned token.
    // No owner union, child Clone, rendering or source sampling occurs here.
    LayerGroupPublication prepare_next_publication() const;
    bool can_commit_next(const LayerGroupPublication&) const noexcept;
    bool commit_next(LayerGroupPublication&&) noexcept;
    // Caller pre-admits preparation_metadata_bytes and proves each available
    // alias is the SAME completed output from its shared renderer/Source ledger.
    // This does not infer a mutation receiver from a supplier or backlink.
    LayerGroupWarmEdit prepare_warm(std::optional<LayerSurfaceAlias> current,
        std::optional<LayerSurfaceAlias> next, bool next_redrawn = false) const;
    bool can_commit_warm(const LayerGroupWarmEdit&) const noexcept;
    bool commit_warm(LayerGroupWarmEdit&&) noexcept;
    LayerSurfaceAlias surface() const;
    std::vector<std::shared_ptr<LayerOwnedChild>> children(bool pending = false) const;
    // Installs the caller's already prepared next membership in the opposite
    // slot; actual GetNextChildren itself only selects an existing slot.
    void set_next_children(Children children);
    void bind_child(std::string name, std::shared_ptr<LayerOwnedChild> child, bool pending = false);
    void erase_child(std::string_view name, bool pending = false);
    void project(Scene&, SceneNodeId parent, SceneNodeId& next_id, bool pending) const override;
    void display_project(Scene&, SceneNodeId, SceneNodeId&, bool,
                         LayerDisplayContext = {}) const override;
    const std::shared_ptr<LayerRendererOwner>& renderer() const noexcept;
private:
    void project_selected(Scene&, SceneNodeId, SceneNodeId&, bool,
                          const LayerDisplayContext*) const;
    explicit LayerGroupOwner(LayerGroupFactory factory);
    void retain_property_groups();
    LayerGroupFactory factory_;
    std::unique_ptr<LayerPropertyBanks> properties_;
    std::array<Children, 2> child_banks_;
    unsigned current_children_ = 0, next_children_ = 0;
    LayerGroupMetadata metadata_;
    std::array<std::shared_ptr<LayerGpuOwner>, 2> intermediate_layers_;
    std::uint64_t revision_ = 1;
    void touch();
};
} // namespace selenis
