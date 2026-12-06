// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/layer_gpu_owner.hpp"
#include "selenis/layer_matrix_cache.hpp"
#include "selenis/ordinary_layer_cache.hpp"
#include "selenis/ordinary_mask_transition.hpp"
#include <limits>
#include <stdexcept>

namespace selenis {
LayerGpuOwner::LayerGpuOwner(std::shared_ptr<LayerPropertyOwners> properties,
                             std::shared_ptr<LayerGpuResetServices> renderer)
    : properties_(std::move(properties)), renderer_(std::move(renderer)) {
    if (!properties_ || !renderer_)
        throw std::invalid_argument("GPU layer requires actual property and renderer owners");
    LayerPropertyValue value;
    // No foreground is a non-drawable Scene group projection, not a fabricated
    // image. This default property owns no actual child membership.
    value.surface.availability = LayerSurfaceAvailability::absent;
    value.cache.availability = LayerSurfaceAvailability::absent;
    property_ = properties_->create(std::move(value));
}
std::shared_ptr<LayerGpuOwner> LayerGpuOwner::create(
    std::shared_ptr<LayerPropertyOwners> properties, std::shared_ptr<LayerGpuResetServices> renderer) {
    auto result = std::shared_ptr<LayerGpuOwner>(new LayerGpuOwner(std::move(properties), std::move(renderer)));
    std::weak_ptr<LayerGpuOwner> weak = result;
    result->registration_attempted_ = true;
    result->renderer_->set_reset_listener(result->identity(), [weak](bool full) {
        if (const auto owner = weak.lock()) owner->on_device_reset(full);
    });
    return result;
}
LayerGpuOwner::~LayerGpuOwner() {
    if (registration_attempted_) renderer_->unset_reset_listener(identity());
}
std::shared_ptr<LayerGpuOwner> LayerGpuOwner::clone(bool copy_state) const {
    // New self/registration happen before true source assignment. False retains
    // the same renderer and leaves the fresh default property/source unchanged.
    auto result = create(properties_, renderer_);
    if (copy_state) {
        LayerGpuAssignmentRetirement retired;
        result->assign_from(property_, retired);
        result->interaction_ = interaction_;
        // Only the fresh empty default value is retired inside this clone.
        retired.retire();
    }
    return result;
}
std::shared_ptr<LayerOwnedChild> LayerGpuOwner::clone_owner(bool copy_state) const { return clone(copy_state); }
LayerPropertyEdit LayerGpuOwner::assign_property(LayerPropertyValue value) {
    if (!value.event_state) value.event_state = property_.event_state();
    auto edit = properties_->prepare({{property_, std::move(value)}});
    if (!properties_->commit(std::move(edit))) throw std::logic_error("stale GPU property assignment");
    return edit;
}
void LayerGpuOwner::assign_from(const LayerPropertyView& source,
                               LayerGpuAssignmentRetirement& retirement) {
    if (!properties_->owns(source))
        throw std::logic_error("GPU property assignment across restored generations is unsupported");
    if (retirement.property.committed() || !retirement.events.empty())
        throw std::logic_error("GPU assignment requires an empty retirement token");
    if (source.same_owner(property_)) return;
    auto value = source.snapshot();
    // These cells represent receiver-local publication fields. Their retained
    // pixel/Source leases remain shared, while later Execute/Display on the
    // copy must not publish into the source receiver. Events follow the
    // existing single base-assignment copy below.
    if (value.node.matrix_cache)
        value.node.matrix_cache = std::make_shared<LayerMatrixCache>(value.node.matrix_cache->read());
    if (value.node.ordinary_cache)
        value.node.ordinary_cache = std::make_shared<OrdinaryLayerCacheOwner>(*value.node.ordinary_cache);
    if (value.node.ordinary_mask_transition)
        value.node.ordinary_mask_transition = std::make_shared<OrdinaryMaskTransitionOwner>(*value.node.ordinary_mask_transition);
    const auto source_events = value.event_state;
    const auto target_events = property_.event_state();
    value.event_state = target_events;
    // The derived PropertyHolder backlink is not in the copied CLayer base.
    value.group_backlink.reset();
    retirement.property = assign_property(std::move(value));
    target_events->assign_copy(*source_events, retirement.events);
}
void LayerGpuOwner::initialize_isolated_alias(LayerPropertyView property, LayerLeafInteraction interaction) {
    if (!properties_->owns(property) || !property.event_state())
        throw std::invalid_argument("GPU isolated property requires the same actual owner authority");
    const auto* value = property.value_readonly();
    if (!value || value->node.kind == SceneNodeKind::group || value->animation_state
        || !value->group_backlink.expired())
        throw std::invalid_argument("GPU isolated alias must be an ordinary image or solid");
    property_ = std::move(property);
    interaction_ = interaction;
}
void LayerGpuOwner::initialize_isolated_intermediate(LayerPropertyView property) {
    if(!properties_->owns(property) || !property.event_state())
        throw std::invalid_argument("restored intermediate needs its actual property authority");
    const auto* value=property.value_readonly();
    if(!value || value->animation_state || !value->group_backlink.expired() || value->node.logical_envelope)
        throw std::invalid_argument("restored intermediate cannot adopt another subtype");
    if(value->node.kind==SceneNodeKind::group){
        if(value->surface.availability!=LayerSurfaceAvailability::absent || value->surface.image || value->surface.source_owner)
            throw std::invalid_argument("cold intermediate has no absent actual Surface");
    }else if(value->node.kind!=SceneNodeKind::image)
        throw std::invalid_argument("restored intermediate must be a cold holder or completed image Source");
    property_=std::move(property);interaction_={};
}
const LayerLeafInteraction& LayerGpuOwner::interaction() const noexcept { return interaction_; }
void LayerGpuOwner::execute(const LayerChildExecutionContext& context) const {
    const auto value = property_.snapshot();
    if (!layer_transform_active(value.transform) || !value.node.properties.transform_active) return;
    const auto forward = compose_affine(context.incoming, value.node.properties.transform);
    if (value.node.matrix_cache) value.node.matrix_cache->update(forward);
    if (!value.node.properties.visible) return;
    if (!context.consume_leaf) throw std::logic_error("GPU Execute requires an actual input consumer");
    context.consume_leaf(property_, interaction_, forward,
        context.alpha * static_cast<float>(value.node.properties.opacity));
}
const void* LayerGpuOwner::identity() const noexcept { return this; }
LayerPropertyView LayerGpuOwner::property(bool) const { return property_; }
void LayerGpuOwner::project(Scene& scene, SceneNodeId parent, SceneNodeId& next_id, bool) const {
    if (!next_id || next_id == std::numeric_limits<SceneNodeId>::max())
        throw std::length_error("GPU projection identity exhausted");
    scene.create(next_id++, property_.snapshot().node, parent);
}
void LayerGpuOwner::on_device_reset(bool full) {
    const auto source = property_.surface();
    if (!full || source.availability != LayerSurfaceAvailability::available) return;
    if (renderer_->delete_source_cache(source)) {
        if (source_update_revision_ == std::numeric_limits<std::uint64_t>::max())
            throw std::length_error("GPU source-update revision exhausted");
        ++source_update_revision_;
    }
}
std::uint64_t LayerGpuOwner::source_update_revision() const noexcept { return source_update_revision_; }
const std::shared_ptr<LayerGpuResetServices>& LayerGpuOwner::renderer() const noexcept { return renderer_; }
} // namespace selenis
