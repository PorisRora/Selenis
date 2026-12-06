// SPDX-License-Identifier: GPL-3.0-or-later
// Included inside runtime_slot_state.cpp's existing value-codec namespace.
constexpr std::size_t maximum_view_property_cells=LayerPropertyOwners::maximum_owners;
template<class W> void property_locators(W& out,const std::vector<RuntimeSlotPropertyLocator>& values) {
    count(out,values.size(),2*maximum_view_property_cells);
    std::pair<PortableSceneNodeId,bool> previous{};
    for(const auto& value:values){const auto key=std::make_pair(value.node,value.next);
        if(!value.node || key<=previous)invalid("resident live cell locators are not canonical");previous=key;out.number(value.node,8);out.number(value.next,1);}
}
void property_locators(ValueReader& in,std::vector<RuntimeSlotPropertyLocator>* out) {
    const auto size=count(in,2*maximum_view_property_cells,9);if(out)out->reserve(size);
    std::pair<PortableSceneNodeId,bool> previous{};
    for(std::size_t i=0;i<size;++i){RuntimeSlotPropertyLocator value{in.number(8),boolean(in)};const auto key=std::make_pair(value.node,value.next);
        if(!value.node || key<=previous)invalid("resident live cell locators are not canonical");previous=key;if(out)out->push_back(value);}
}
void resident_detached_property_policy(const RuntimeSlotDetachedProperty& value,RuntimeSlotLimits limits) {
    if((value.scene.version<6 || value.scene.version>PortableSceneState::current_version) || value.scene.nodes.size()!=1
        || value.scene.nodes.front().id!=1 || value.scene.nodes.front().parent || !value.scene.programs.empty()
        || value.scene.nodes.front().shader || value.color_multiply>0xffffff
        || static_cast<unsigned>(value.surface)>2 || static_cast<unsigned>(value.cache)>2
        || ((value.surface==LayerSurfaceAvailability::available)!=bool(value.surface_image))
        || ((value.cache==LayerSurfaceAvailability::available)!=bool(value.cache_image)))
        invalid("detached resident property has an incomplete or unsupported single-cell value");
    (void)compose_layer_transform(value.transform);portable_scene_payload_bytes(value.scene,limits.scene);
}
template<class W> void resident_property_cells(W& out,const RuntimeSlotViews& value,RuntimeSlotLimits limits) {
    count(out,value.event_cells.size(),maximum_view_property_cells);
    for(std::size_t i=0;i<value.event_cells.size();++i){const auto& row=value.event_cells[i];if(row.id!=i+1)invalid("resident event IDs are not canonical");
        out.number(row.id,4);property_locators(out,row.live);listeners(out,row.value);out.number(row.previous_hit,1);
        for(double v:{row.drag_start.x,row.drag_start.y,row.layer_start.x,row.layer_start.y}){finite(v);if(std::abs(v)>1000000)invalid("resident drag origin exceeds coordinate scope");out.real(v);}}
    count(out,value.properties.size(),maximum_view_property_cells);
    for(std::size_t i=0;i<value.properties.size();++i){const auto& row=value.properties[i];if(row.id!=i+1 || !row.event)invalid("resident property IDs/event producer are invalid");
        out.number(row.id,4);out.number(row.event,4);property_locators(out,row.live);out.number(bool(row.detached),1);
        if(row.detached){const auto& d=*row.detached;resident_detached_property_policy(d,limits);out.text(encode_portable_scene_state(d.scene,limits.scene));
            transform(out,d.transform);out.number(d.color_multiply,4);out.number(static_cast<unsigned>(d.surface),1);out.number(static_cast<unsigned>(d.cache),1);out.number(d.surface_image,8);out.number(d.cache_image,8);}}
    count(out,value.temporary_drag.size(),maximum_view_property_cells);
    for(const auto& row:value.temporary_drag){out.number(row.event,4);out.number(row.original_draggable,1);count(out,row.bindings.size(),2*maximum_view_property_cells);
        for(const auto& binding:row.bindings){out.number(binding.property,4);out.number(binding.next,1);}}
}
void resident_property_cells(ValueReader& in,RuntimeSlotViews* out,const PortableImages&,RuntimeSlotLimits limits) {
    const auto events=count(in,maximum_view_property_cells,46);if(out)out->event_cells.reserve(events);
    for(std::size_t i=0;i<events;++i){RuntimeSlotEventCell row;row.id=number<std::uint32_t>(in,nullptr);if(row.id!=i+1)invalid("resident event IDs are not canonical");
        property_locators(in,out?&row.live:nullptr);listeners(in,out?&row.value:nullptr);row.previous_hit=boolean(in);
        row.drag_start={real(in),real(in)};row.layer_start={real(in),real(in)};
        for(double v:{row.drag_start.x,row.drag_start.y,row.layer_start.x,row.layer_start.y})if(std::abs(v)>1000000)invalid("resident drag origin exceeds coordinate scope");
        if(out)out->event_cells.push_back(std::move(row));}
    const auto properties=count(in,maximum_view_property_cells,13);if(out)out->properties.reserve(properties);
    for(std::size_t i=0;i<properties;++i){RuntimeSlotPropertyCell row;row.id=number<std::uint32_t>(in,nullptr);row.event=number<std::uint32_t>(in,nullptr);
        if(row.id!=i+1 || !row.event)invalid("resident property IDs/event producer are invalid");property_locators(in,out?&row.live:nullptr);
        if(boolean(in)){RuntimeSlotDetachedProperty d;const auto scene=in.text(std::min(view_limit(limits),limits.scene.payload_bytes));
            d.transform=transform(in);d.color_multiply=number<std::uint32_t>(in,nullptr);d.surface=static_cast<LayerSurfaceAvailability>(in.number(1));d.cache=static_cast<LayerSurfaceAvailability>(in.number(1));d.surface_image=in.number(8);d.cache_image=in.number(8);
            if(out){d.scene=decode_portable_scene_state(scene,limits.scene);resident_detached_property_policy(d,limits);row.detached=std::move(d);}}
        if(out)out->properties.push_back(std::move(row));}
    const auto latches=count(in,maximum_view_property_cells,9);if(out)out->temporary_drag.reserve(latches);
    for(std::size_t i=0;i<latches;++i){RuntimeSlotTemporaryDragCell row;row.event=number<std::uint32_t>(in,nullptr);row.original_draggable=boolean(in);
        const auto n=count(in,2*maximum_view_property_cells,5);if(out)row.bindings.reserve(n);
        for(std::size_t j=0;j<n;++j){RuntimeSlotTemporaryDragBinding b{number<std::uint32_t>(in,nullptr),boolean(in)};if(out)row.bindings.push_back(b);}if(out)out->temporary_drag.push_back(std::move(row));}
}
const RuntimeSlotPropertyCell& resident_property_reference(const RuntimeSlotState& state,RuntimeSlotPropertyId id) {
    if(!id || id>state.views.properties.size() || state.views.properties[id-1].id!=id)invalid("resident property reference is absent");return state.views.properties[id-1];
}
const RuntimeSlotEventCell& resident_event_reference(const RuntimeSlotState& state,RuntimeSlotEventCellId id) {
    if(!id || id>state.views.event_cells.size() || state.views.event_cells[id-1].id!=id)invalid("resident event reference is absent");return state.views.event_cells[id-1];
}
void resident_property_cells_policy(const RuntimeSlotState& state,RuntimeSlotLimits limits) {
    const auto& views=state.views;bound(views.properties.size(),maximum_view_property_cells);bound(views.event_cells.size(),maximum_view_property_cells);bound(views.temporary_drag.size(),maximum_view_property_cells);
    if(views.version<3 && (!views.properties.empty() || !views.event_cells.empty() || !views.temporary_drag.empty() || !views.outgoing_backlog.empty()))invalid("legacy Views cannot encode actual property/event/drag cells");
    std::set<std::pair<PortableSceneNodeId,bool>> event_places,property_places;
    const auto locate=[&](const RuntimeSlotPropertyLocator& at){const auto bank=at.next?1u:0u;
        if(!at.node || !state.extras.interactions[bank].count(at.node) || !state.extras.layer_events[bank].count(at.node)
            || std::none_of(state.scenes[bank].nodes.begin(),state.scenes[bank].nodes.end(),[&](const auto& n){return n.id==at.node;}))invalid("resident locator has no actual Scene/interaction/event producer");};
    for(std::size_t i=0;i<views.event_cells.size();++i){const auto& row=views.event_cells[i];if(row.id!=i+1)invalid("resident event identity differs from canonical order");
        for(const auto& at:row.live){locate(at);if(!event_places.emplace(at.node,at.next).second)invalid("resident event locators merge separate IDs");
            const auto& existing=state.extras.layer_events[at.next?1:0].at(at.node);
            const auto a=encoded(LayerEventHolder::maximum_payload_bytes,[&](auto& w){listeners(w,existing);});
            const auto b=encoded(LayerEventHolder::maximum_payload_bytes,[&](auto& w){listeners(w,row.value);});
            if(a!=b)invalid("resident event value differs from the captured live Scene event cell");}}
    for(std::size_t i=0;i<views.properties.size();++i){const auto& row=views.properties[i];if(row.id!=i+1 || row.live.empty()!=bool(row.detached))invalid("resident property has no exact live/detached role");
        const auto& event=resident_event_reference(state,row.event);
        for(const auto& at:row.live){locate(at);if(!property_places.emplace(at.node,at.next).second)invalid("resident property locators merge separate IDs");
            if(std::none_of(event.live.begin(),event.live.end(),[&](const auto& e){return e.node==at.node && e.next==at.next;}))invalid("resident property event alias differs from its actual live locator");}
        if(row.detached){resident_detached_property_policy(*row.detached,limits);
            if(row.detached->scene.nodes.front().logical_envelope && row.detached->scene.nodes.front().logical_envelope->kind==SceneLogicalEnvelopeKind::ui_content
                && std::none_of(views.outgoing_backlog.begin(),views.outgoing_backlog.end(),[&](const auto& out){return out.position==row.id;}))
                invalid("detached UI property lacks its actual outgoing Backlog producer");const auto image=[&](PortableImageId id){if(id && std::none_of(state.images.images.begin(),state.images.images.end(),[&](const auto& x){return x.id==id;}))invalid("resident detached property image is absent");};
            image(row.detached->surface_image);image(row.detached->cache_image);for(const auto& node:row.detached->scene.nodes)image(node.image);}}
    // Catalog rows are actual retained owners, never spare value records.
    std::set<RuntimeSlotPropertyId> used_properties;
    std::set<RuntimeSlotEventCellId> used_events;
    for(const auto& outgoing:views.outgoing_backlog) {
        (void)resident_property_reference(state,outgoing.position);
        used_properties.insert(outgoing.position);
    }
    if(views.resident && views.resident->position) {
        (void)resident_property_reference(state,views.resident->position);
        used_properties.insert(views.resident->position);
    }
    for(const auto& latch:views.temporary_drag) {
        used_events.insert(latch.event);
        for(const auto& binding:latch.bindings)if(binding.property)used_properties.insert(binding.property);
    }
    for(const auto& owner:views.ordinary.owners){used_properties.insert(owner.current);used_properties.insert(owner.next);}
    for(const auto& property:views.ordinary.property_sources)used_properties.insert(property.first);
    for(const auto& property:views.ordinary.property_animations)used_properties.insert(property.first);
    for(const auto id:views.ordinary.displayed_animations)used_properties.insert(id);
    for(const auto& receiver:views.ordinary.intermediate_receivers)used_properties.insert(receiver.property);
    for(const auto& property:views.properties) {
        if(!used_properties.count(property.id))invalid("resident property has no retained consumer");
        used_events.insert(property.event);
    }
    for(const auto& event:views.event_cells)
        if(!used_events.count(event.id))invalid("resident event has no retained consumer");
    std::set<RuntimeSlotEventCellId> latches;
    if(!views.temporary_drag.empty() && (!views.resident || views.resident->script.kind!=ScriptResidentKind::hide))invalid("temporary drag has no actual Hide activity owner");
    for(const auto& latch:views.temporary_drag){(void)resident_event_reference(state,latch.event);
        if(!latch.original_draggable || latch.bindings.empty() || !latches.insert(latch.event).second)invalid("temporary drag lacks a unique originally true event producer");
        for(const auto& binding:latch.bindings)if(binding.property && resident_property_reference(state,binding.property).event!=latch.event)invalid("temporary drag binding refers to another actual event cell");}
}
