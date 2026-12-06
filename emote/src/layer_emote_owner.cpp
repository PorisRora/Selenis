// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/layer_emote_owner.hpp"
#include "selenis/layer_matrix_cache.hpp"
#include "selenis/ordinary_layer_cache.hpp"
#include <limits>
#include <stdexcept>

namespace selenis {
namespace {
SceneNode completed_node(const LayerEmoteOwner& owner,bool pending) {
    const auto actual=owner.surface(pending);
    const auto selected=owner.property(pending);
    if (actual && (!selected.value_readonly()->emote_output_published || !actual->source()) && actual->player())
        throw std::logic_error("cloned E-mote Surface needs its first explicit Display before projection");
    return selected.snapshot().node;
}
void project_node(Scene& destination,SceneNodeId parent,SceneNodeId& next_id,SceneNode node) {
    if (!next_id || next_id==std::numeric_limits<SceneNodeId>::max())
        throw std::length_error("layer projection identity exhausted");
    destination.create(next_id++,std::move(node),parent);
}
LayerPropertyValue restored_value(const std::shared_ptr<EmoteSurface>& surface, LayerPropertyValue value) {
    if (!surface || !surface->player() || value.emote_surface
            || value.animation_state || !value.group_backlink.expired())
        throw std::invalid_argument("E-mote restore requires a loaded model and an unbound property");
    const auto output = surface->source();
    if (output) {
        if (value.node.kind != SceneNodeKind::image || value.node.source_owner != output
                || value.surface.source_owner != output || value.node.image)
            throw std::invalid_argument("restored E-mote property and Surface output differ");
    } else {
        if (value.node.kind != SceneNodeKind::emote_pending
                || value.node.image || value.node.source_owner || value.surface.source_owner || value.surface.image
                || value.emote_output_published || value.node.bounds.width != surface->width()
                || value.node.bounds.height != surface->height())
            throw std::invalid_argument("restored cold E-mote descriptor and model differ");
    }
    value.emote_surface = surface;
    value.emote_output_published = bool(output);
    return value;
}
}
LayerEmoteOwner::LayerEmoteOwner(std::shared_ptr<LayerPropertyOwners> properties,
        LayerPropertyBanks banks) : properties_(std::move(properties)), banks_(std::move(banks)) {}
std::shared_ptr<LayerEmoteOwner> LayerEmoteOwner::create(
        std::shared_ptr<LayerPropertyOwners> properties, std::shared_ptr<EmoteSurface> surface,
        LayerPropertyValue initial, bool current_only) {
    if (!properties || !surface || !surface->player())
        throw std::invalid_argument("E-mote layer requires a loaded model Surface");
    if (initial.animation_state || !initial.group_backlink.expired() || initial.emote_surface)
        throw std::invalid_argument("E-mote layer cannot adopt another actual subtype payload");
    if (auto pixels = surface->source()) {
        initial = prepare_layer_property_surface(std::move(initial), std::move(pixels));
        initial.emote_output_published = true;
    } else {
        initial.node.kind = SceneNodeKind::emote_pending;
        initial.node.bounds = {0, 0, double(surface->width()), double(surface->height())};
    }
    initial.emote_surface = surface;
    auto property=properties->create(std::move(initial));
    surface->metadata_sealed_ = true;
    return std::shared_ptr<LayerEmoteOwner>(new LayerEmoteOwner(std::move(properties),
        LayerPropertyBanks(std::move(property),current_only)));
}
std::shared_ptr<LayerEmoteOwner> LayerEmoteOwner::restore(
        std::shared_ptr<LayerPropertyOwners> properties, std::shared_ptr<EmoteSurface> current_surface,
        LayerPropertyValue current, std::optional<std::pair<std::shared_ptr<EmoteSurface>,
        LayerPropertyValue>> next, bool current_only) {
    if (!properties || (next && (current_only || next->first == current_surface)))
        throw std::invalid_argument("E-mote restore selected invalid property banks");
    current = restored_value(current_surface, std::move(current));
    if (next) next->second = restored_value(next->first, std::move(next->second));
    auto current_view = properties->create(std::move(current));
    auto next_view = next ? properties->create(std::move(next->second)) : current_view;
    auto banks = LayerPropertyBanks::from_aliases(current_view, next_view, current_only);
    auto result = std::shared_ptr<LayerEmoteOwner>(new LayerEmoteOwner(std::move(properties), std::move(banks)));
    current_surface->metadata_sealed_ = true;
    if (next) next->first->metadata_sealed_ = true;
    return result;
}
std::shared_ptr<LayerEmoteOwner> LayerEmoteOwner::restore_aliases(
        std::shared_ptr<LayerPropertyOwners> properties, std::shared_ptr<EmoteSurface> current_surface,
        LayerPropertyView current, std::optional<std::pair<std::shared_ptr<EmoteSurface>,
        LayerPropertyView>> next, bool current_only) {
    if (!properties || !properties->owns(current) || (next && (current_only
            || next->first == current_surface || current.same_owner(next->second)
            || !properties->owns(next->second))))
        throw std::invalid_argument("E-mote restore selected invalid imported property aliases");
    std::vector<LayerPropertyWrite> writes;
    writes.push_back({current, restored_value(current_surface, *current.value_readonly())});
    if (next) writes.push_back({next->second, restored_value(next->first, *next->second.value_readonly())});
    auto banks = LayerPropertyBanks::from_aliases(current, next ? next->second : current, current_only);
    auto result = std::shared_ptr<LayerEmoteOwner>(new LayerEmoteOwner(properties, std::move(banks)));
    auto edit = properties->attach_restored_emote(std::move(writes));
    if (!properties->commit(std::move(edit))) throw std::logic_error("stale E-mote restore edit");
    edit.retire();
    current_surface->metadata_sealed_ = true;
    if (next) next->first->metadata_sealed_ = true;
    return result;
}
LayerPropertyView LayerEmoteOwner::property(bool pending) const {
    return pending ? banks_.next_readonly() : banks_.current();
}
std::shared_ptr<EmoteSurface> LayerEmoteOwner::surface(bool pending) const {
    const auto view=property(pending);
    if (!view.valid())
        throw std::logic_error("E-mote layer selected an unavailable Surface after a failed fork");
    return view.value_readonly()->emote_surface;
}
LayerPropertyView LayerEmoteOwner::clone_property(const LayerPropertyView& selected) const {
    if (!selected.valid()) throw std::logic_error("E-mote clone requires a live property");
    const auto actual=selected.value_readonly()->emote_surface;
    if (!actual) return properties_->copy_property(selected);
    return properties_->copy_emote_property(selected,[actual] { return actual->clone(true); });
}
LayerPropertyView LayerEmoteOwner::writable_property() {
    return banks_.next_writable(*properties_,[this](const LayerPropertyView& selected) {
        return clone_property(selected);
    });
}
LayerPropertyView LayerEmoteOwner::publish_next() noexcept { return banks_.publish_next(); }
std::shared_ptr<LayerOwnedChild> LayerEmoteOwner::clone_owner(bool copy_state) const {
    auto copied = copy_state ? clone_property(banks_.current()) : properties_->create({});
    return std::shared_ptr<LayerEmoteOwner>(new LayerEmoteOwner(properties_,
        LayerPropertyBanks(std::move(copied),copy_state && banks_.current_only())));
}
LayerPropertyEdit LayerEmoteOwner::display(bool pending, const std::function<void(const SceneNode&)>& publish) const {
    const auto view=property(pending);
    const auto actual=surface(pending);
    if (!actual) return {};
    const auto previous_revision=view.revision();
    actual->display();
    if (!view.same_owner(property(pending)) || view.revision()!=previous_revision
        || surface(pending)!=actual)
        throw std::logic_error("E-mote property changed during producer callback");
    // A new frame is not the Layer SetSurface command. Preserve masks, clip,
    // transforms and intermediate configuration; retire only the old output
    // and raster cache. Surface dimensions/format are fixed by this owner.
    auto output=actual->source();
    if (!output) {
        // A retired cold Surface has no frame to project. A completed frame,
        // if present, follows the same publication path as a reused frame.
        if (!actual->player()) return {};
        throw std::logic_error("E-mote Display did not produce a completed frame");
    }
    auto value=view.snapshot();
    value.node.kind = SceneNodeKind::image;
    value.node.image.reset(); value.node.source_owner=output;
    value.node.surface_format=unsigned(output->format());
    value.node.ordinary_cache=std::make_shared<OrdinaryLayerCacheOwner>();
    value.surface={LayerSurfaceAvailability::available,{},std::move(output)};
    value.cache={LayerSurfaceAvailability::absent,{},{}};
    value.emote_output_published=true;
    const auto node = value.node;
    auto edit=properties_->prepare_emote_display({view,std::move(value)});
    if (!properties_->can_commit(edit)) throw std::logic_error("stale E-mote Display edit");
    if (publish) publish(node);
    if (!properties_->commit(std::move(edit)))
        throw std::logic_error("E-mote property changed during frame publication");
    return edit; // Caller retires the old pixel/owner value at its safe point.
}
void LayerEmoteOwner::project(Scene& destination,SceneNodeId parent,
        SceneNodeId& next_id,bool pending) const {
    project_node(destination,parent,next_id,completed_node(*this,pending));
}
void LayerEmoteOwner::display_project(Scene& destination,SceneNodeId parent,
        SceneNodeId& next_id,bool pending,LayerDisplayContext context) const {
    const auto selected=property(pending);
    if (!selected.valid()) throw std::logic_error("E-mote Display has no selected property");
    if (!layer_display_alpha(*selected.value_readonly(),context)) {
        auto node = selected.value_readonly()->node.kind == SceneNodeKind::emote_pending
            ? selected.value_readonly()->node : completed_node(*this,pending);
        node.properties.visible=false;
        node.properties.transform_active=false;
        project_node(destination,parent,next_id,std::move(node));
        return;
    }
    // Hold the replaced value until this visit's immutable output has entered
    // the Scene. No Surface-identity or clock deduplication is permitted here.
    auto retired=display(pending);
    project(destination,parent,next_id,pending);
    retired.retire();
}
void LayerEmoteOwner::execute(const LayerChildExecutionContext& context) const {
    const auto selected=property(false);
    if (!selected.valid()) throw std::logic_error("E-mote Execute has no current property");
    const auto value=selected.snapshot();
    if (!layer_transform_active(value.transform) || !value.node.properties.transform_active) return;
    const auto forward=compose_affine(context.incoming,value.node.properties.transform);
    if (value.node.matrix_cache) value.node.matrix_cache->update(forward);
    if (!value.node.properties.visible) return;
    if (!context.consume_leaf) throw std::logic_error("E-mote Execute requires actual input consumer");
    LayerLeafInteraction input;
    const auto actual=surface(false);
    if (actual) { input.surface_width=actual->width(); input.surface_height=actual->height(); }
    context.consume_leaf(selected,input,forward,
        context.alpha*static_cast<float>(value.node.properties.opacity));
}
} // namespace selenis
