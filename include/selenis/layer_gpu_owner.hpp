// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "layer_group_owner.hpp"
#include "layer_event_owner.hpp"
#include <functional>

namespace selenis {
// Original owning renderer adapter. A subscription is an actual keyed owning
// callback, not a declaration that platform context-loss recovery is supported.
// Constructor-copy failure cleanup is a separately stated project policy.
class LayerGpuResetServices : public LayerRendererOwner {
public:
    virtual void set_reset_listener(const void* receiver, std::function<void(bool)> callback) = 0;
    virtual void unset_reset_listener(const void* receiver) noexcept = 0;
    virtual bool delete_source_cache(const LayerSurfaceAlias& source) = 0;
};
struct LayerGpuAssignmentRetirement {
    LayerPropertyEdit property;
    LayerEventAssignmentRetirement events;
    void retire() noexcept { events.retire(); property.retire(); }
};
class LayerGpuOwner final : public LayerOwnedChild,
                            public std::enable_shared_from_this<LayerGpuOwner> {
public:
    static std::shared_ptr<LayerGpuOwner> create(
        std::shared_ptr<LayerPropertyOwners> properties,
        std::shared_ptr<LayerGpuResetServices> renderer);
    ~LayerGpuOwner();
    std::shared_ptr<LayerGpuOwner> clone(bool copy_state) const;
    std::shared_ptr<LayerOwnedChild> clone_owner(bool copy_state) const override;
    const void* identity() const noexcept override;
    LayerPropertyView property(bool pending) const override;
    void execute(const LayerChildExecutionContext&) const override;
    const LayerLeafInteraction& interaction() const noexcept;
    void project(Scene&, SceneNodeId parent, SceneNodeId& next_id, bool pending) const override;
    // Project geometry/source publication keeps this receiver's event cell.
    // The returned edit holds replaced values until caller retirement.
    LayerPropertyEdit assign_property(LayerPropertyValue value);
    // Ordinary supported base-copy order: publish scalar/resource fields first,
    // then U's ordered callback assignment. A later copythrow retains earlier
    // effects. Establish the empty retirement token outside the calling try;
    // both success and failure retain replaced values until the safe point.
    void assign_from(const LayerPropertyView& source, LayerGpuAssignmentRetirement& retirement);
    std::uint64_t source_update_revision() const noexcept;
    const std::shared_ptr<LayerGpuResetServices>& renderer() const noexcept;
private:
    friend class ActualLayerFactory;
    // The actual factory adopts an isolated real property alias, never a DTO
    // copy that would replace the registered property/event owner identity.
    void initialize_isolated_alias(LayerPropertyView property, LayerLeafInteraction interaction);
    void initialize_isolated_intermediate(LayerPropertyView property);
    LayerGpuOwner(std::shared_ptr<LayerPropertyOwners>, std::shared_ptr<LayerGpuResetServices>);
    void on_device_reset(bool full);
    std::shared_ptr<LayerPropertyOwners> properties_;
    std::shared_ptr<LayerGpuResetServices> renderer_;
    LayerPropertyView property_;
    LayerLeafInteraction interaction_;
    bool registration_attempted_ = false;
    std::uint64_t source_update_revision_ = 0;
};
} // namespace selenis
