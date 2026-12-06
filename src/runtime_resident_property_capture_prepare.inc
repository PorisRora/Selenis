// SPDX-License-Identifier: GPL-3.0-or-later
// Included in runtime.cpp beside the existing resident Text helpers.
using RuntimeSlotPropertyLocatorProducer = std::function<std::vector<RuntimeSlotPropertyLocator>(const LayerPropertyView&)>;
using RuntimeSlotEventLocatorProducer = std::function<std::vector<RuntimeSlotPropertyLocator>(const std::shared_ptr<LayerEventHolder>&)>;
using RuntimeSlotPropertyLocatorResolver = std::function<LayerPropertyView(const RuntimeSlotPropertyLocator&)>;
using RuntimeSlotEventLocatorResolver = std::function<std::shared_ptr<LayerEventHolder>(const RuntimeSlotPropertyLocator&)>;
using RuntimeSlotPreparedViewProperties = std::map<RuntimeSlotPropertyId,LayerPropertyView>;
using RuntimeSlotPreparedViewEvents = std::map<RuntimeSlotEventCellId,std::shared_ptr<LayerEventHolder>>;
struct RuntimeSlotViewPropertyCapture {
    RuntimeSlotViews& values;
    PortableImageCapture& images;
    std::shared_ptr<LayerPropertyOwners> factory;
    RuntimeSlotPropertyLocatorProducer property_locator;
    RuntimeSlotEventLocatorProducer event_locator;
    PortableSceneLimits limits;
    RuntimeSlotSourceCapture* ordinary_sources=nullptr;
    bool ordinary_group_backlinks=false; // Enabled only by the explicit Views4 owner recipe producer.
    std::vector<LayerPropertyView> held_properties;
    std::vector<std::shared_ptr<LayerEventHolder>> held_events;
    RuntimeSlotViewPropertyCapture(RuntimeSlotViews& v,PortableImageCapture& i,
        std::shared_ptr<LayerPropertyOwners> f,RuntimeSlotPropertyLocatorProducer p,
        RuntimeSlotEventLocatorProducer e,PortableSceneLimits l)
        : values(v),images(i),factory(std::move(f)),property_locator(std::move(p)),event_locator(std::move(e)),limits(l) {}
    RuntimeSlotEventCellId event_reference(const std::shared_ptr<LayerEventHolder>& holder) {
        if(!holder || holder->mutation_active())throw std::logic_error("resident event catalog needs its idle actual holder");
        for(std::size_t i=0;i<held_events.size();++i)if(held_events[i]->same_owner(*holder))return static_cast<RuntimeSlotEventCellId>(i+1);
        if(held_events.size()>=LayerPropertyOwners::maximum_owners)throw std::length_error("resident event catalog exceeds actual owner bound");
        const auto source=holder->read();RuntimeSlotEventCell item;item.id=static_cast<RuntimeSlotEventCellId>(held_events.size()+1);
        item.live=event_locator(holder);item.value.enabled=source->state.enabled;item.value.draggable=source->state.draggable;
        item.previous_hit=source->state.previous_hit;item.drag_start=source->state.drag_start;item.layer_start=source->state.layer_start;
        for(unsigned i=0;i<6;++i){if(bool(source->callbacks[i])!=source->state.callback_present[i])throw std::logic_error("resident event callback presence differs from its actual holder");
            if(source->callbacks[i]){if(source->callbacks[i]->callback)throw std::logic_error("resident event catalog cannot archive an opaque callback");item.value.callbacks[i]=*source->callbacks[i];}}
        values.event_cells.push_back(std::move(item));held_events.push_back(holder);values.version=3;return static_cast<RuntimeSlotEventCellId>(held_events.size());
    }
    RuntimeSlotPropertyId reference(const LayerPropertyView& property) {
        if(!factory || !factory->owns(property))throw std::logic_error("resident property catalog has a foreign or retired generation");
        for(std::size_t i=0;i<held_properties.size();++i)if(held_properties[i].same_owner(property)){const auto id=static_cast<RuntimeSlotPropertyId>(i+1);if(ordinary_sources)ordinary_sources->property(id,property.snapshot());return id;}
        if(held_properties.size()>=LayerPropertyOwners::maximum_owners)throw std::length_error("resident property catalog exceeds actual owner bound");
        const auto value=property.snapshot();RuntimeSlotPropertyCell item;item.id=static_cast<RuntimeSlotPropertyId>(held_properties.size()+1);
        item.event=value.event_state?event_reference(value.event_state):0;item.live=property_locator(property);
        if(ordinary_sources)ordinary_sources->property(item.id,value);
        if(item.live.empty()){
            if((!ordinary_sources && (value.node.source_owner || value.surface.source_owner || value.cache.source_owner)) || value.animation_state
                || (!ordinary_group_backlinks && !value.group_backlink.expired()) || value.node.shader || !value.shader.shader.empty()
                || !value.shader.constants.empty() || !value.shader.textures.empty() || (!ordinary_sources && value.node.has_intermediate_allocation_state()))
                throw std::logic_error(std::string("detached resident property has unsupported owner: ")
                    + (value.node.source_owner || value.surface.source_owner || value.cache.source_owner ? "mutable source"
                        : value.animation_state ? "animation" : !value.group_backlink.expired() ? "Group backlink"
                        : value.node.has_intermediate_allocation_state() ? "completed intermediate state" : "shader"));
            RuntimeSlotDetachedProperty detached;Scene scene;scene.create(1,ordinary_sources?ordinary_sources->node(value.node):value.node);
            PortableSceneCaptureBindings nodes;std::set<SceneNodeId> ui_nodes;
            if(value.node.logical_envelope && value.node.logical_envelope->kind==SceneLogicalEnvelopeKind::ui_content)ui_nodes.insert(1);
            detached.scene=export_portable_scene_state(scene,images,nodes,limits,{},ui_nodes);
            detached.transform=value.transform;detached.color_multiply=value.color_multiply;
            detached.surface=value.surface.availability;detached.cache=value.cache.availability;
            if(value.surface.image)detached.surface_image=images.add(value.surface.image);
            if(value.cache.image)detached.cache_image=images.add(value.cache.image);
            if(ordinary_sources && value.surface.source_owner)detached.surface_image=images.add(ordinary_sources->sample(value.surface.source_owner).rgba);
            if(ordinary_sources && value.cache.source_owner)detached.cache_image=images.add(ordinary_sources->sample(value.cache.source_owner).rgba);
            item.detached=std::move(detached);
        }
        values.properties.push_back(std::move(item));held_properties.push_back(property);values.version=3;return static_cast<RuntimeSlotPropertyId>(held_properties.size());
    }
};
const LayerPropertyView& prepared_runtime_slot_view_property(RuntimeSlotPropertyId id,const RuntimeSlotPreparedViewProperties& values) {
    const auto found=values.find(id);if(!id || found==values.end() || !found->second.valid())throw std::invalid_argument("resident has no actual prepared property cell");return found->second;
}
void prepare_runtime_slot_property_cells(const RuntimeSlotState& state,const PortableImageBindings& images,
    const std::shared_ptr<LayerPropertyOwners>& factory,RuntimeSlotPropertyLocatorResolver property_locator,
    RuntimeSlotEventLocatorResolver event_locator,RuntimeSlotPreparedViewProperties& properties,
    RuntimeSlotPreparedViewEvents& events,PortableSceneLimits limits) {
    if(!factory || !properties.empty() || !events.empty())throw std::invalid_argument("resident property import requires isolated empty catalogs");
    for(const auto& item:state.views.event_cells){
        std::shared_ptr<LayerEventHolder> holder;
        for(const auto& where:item.live){auto candidate=event_locator(where);if(!candidate || (holder && !holder->same_owner(*candidate)))throw std::invalid_argument("resident event locators do not resolve to one actual cell");holder=std::move(candidate);}
        if(!holder)holder=std::make_shared<LayerEventHolder>();
        for(const auto& old:events)if(holder->same_owner(*old.second))throw std::invalid_argument("resident event IDs merge actual distinct cells");
        LayerEventValue value;value.state.enabled=item.value.enabled;value.state.draggable=item.value.draggable;
        value.state.previous_hit=item.previous_hit;value.state.drag_start=item.drag_start;value.state.layer_start=item.layer_start;
        for(unsigned i=0;i<6;++i)if(item.value.callbacks[i]){if(item.value.callbacks[i]->callback)throw std::invalid_argument("resident event import cannot clone an opaque callback");value.callbacks[i]=std::make_shared<const OwnedLayerListener>(*item.value.callbacks[i]);value.state.callback_present[i]=true;}
        auto edit=holder->prepare(std::move(value));if(!holder->commit(std::move(edit)))throw std::logic_error("isolated resident event holder became stale");edit.retire();
        events.emplace(item.id,std::move(holder));
    }
    for(const auto& item:state.views.properties){
        LayerPropertyView property;
        for(const auto& where:item.live){auto candidate=property_locator(where);if(!factory->owns(candidate) || (property.valid() && !property.same_owner(candidate)))throw std::invalid_argument("resident property locators do not resolve to one actual cell");property=std::move(candidate);}
        const auto event=item.event?events.at(item.event):std::shared_ptr<LayerEventHolder>{};
        if(property.valid()){
            if(item.detached)throw std::invalid_argument("resident property cannot be both live and detached");
            const auto actual=property.event_state();if(bool(actual)!=bool(event) || (actual && !actual->same_owner(*event)))throw std::invalid_argument("resident property resolves to a different actual event owner");
        }else{
            if(!item.detached)throw std::invalid_argument("detached resident property has no complete value");
            const auto& source=*item.detached;Scene scene;PortableSceneBindings binding;binding.nodes.emplace(1,1);
            restore_portable_scene_state(scene,source.scene,images,binding,limits);
            LayerPropertyValue value;value.node=scene.node(1);value.transform=source.transform;value.color_multiply=source.color_multiply;
            value.surface.availability=source.surface;value.cache.availability=source.cache;
            if(source.surface_image)value.surface.image=images.at(source.surface_image);
            if(source.cache_image)value.cache.image=images.at(source.cache_image);
            value.event_state=event;property=value.node.kind==SceneNodeKind::emote_pending ? factory->create_restored_emote_placeholder(std::move(value)) : factory->create(std::move(value));
        }
        for(const auto& old:properties)if(property.same_owner(old.second))throw std::invalid_argument("resident property IDs merge actual distinct cells");
        properties.emplace(item.id,std::move(property));
    }
}
