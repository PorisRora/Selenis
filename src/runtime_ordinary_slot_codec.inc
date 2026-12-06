// SPDX-License-Identifier: GPL-3.0-or-later
// Included by the joint slot value codec; no Runtime/backend work occurs here.
constexpr std::size_t maximum_ordinary_slot_owners=4096;
template<class W> void ordinary_surface_alias(W& out,const RuntimeSlotSurfaceAlias& value) {
    out.number(static_cast<unsigned>(value.availability),1);out.number(value.image,8);out.number(value.source,4);
}
RuntimeSlotSurfaceAlias ordinary_surface_alias(ValueReader& in) {
    return {static_cast<LayerSurfaceAvailability>(in.number(1)),in.number(8),number<std::uint32_t>(in,nullptr)};
}
template<class W> void ordinary_graph(W& out,const RuntimeSlotOrdinaryGraph& graph) {
    count(out,graph.owners.size(),maximum_ordinary_slot_owners);
    for(const auto& row:graph.owners){out.number(row.id,4);out.number(row.group,1);out.number(row.current_only,1);out.number(row.shared_children,1);
        out.number(row.intermediate_format,4);out.number(row.intermediate_enabled,1);
        for(const auto& alias:row.intermediate)ordinary_surface_alias(out,alias);
        for(const auto id:row.intermediate_receivers)out.number(id,4);
        out.number(row.current,4);out.number(row.next,4);
        for(const auto& bank:row.children){count(out,bank.size(),maximum_ordinary_slot_owners);for(const auto& item:bank){text(out,item.first,1024);out.number(item.second,4);}}
        out.number(row.threshold,4);for(auto value:row.drag_area){finite(value);out.scalar(value);}out.number(row.surface_width,4);out.number(row.surface_height,4);
        out.number(bool(row.filled_alpha),1);if(row.filled_alpha)out.number(*row.filled_alpha,1);
    }
    for(const auto* map:{&graph.placements,&graph.tween_targets}){count(out,map->size(),maximum_ordinary_slot_owners*2);for(const auto& row:*map){out.number(row.first,8);out.number(row.second,4);}}
    count(out,graph.backlinks.size(),maximum_ordinary_slot_owners);for(const auto& row:graph.backlinks){out.number(row.first,4);out.number(row.second,4);}
    count(out,graph.sources.size(),PortableImageLimits::maximum_images);
    for(const auto& source:graph.sources){out.number(source.id,4);out.number(source.image,8);out.number(source.format,4);out.number(source.captured_revision,8);}
    count(out,graph.intermediate_receivers.size(),maximum_ordinary_slot_owners);
    for(const auto& receiver:graph.intermediate_receivers){out.number(receiver.id,4);out.number(receiver.property,4);}
    count(out,graph.property_sources.size(),maximum_ordinary_slot_owners);
    for(const auto& row:graph.property_sources){out.number(row.first,4);out.number(row.second.node,4);ordinary_surface_alias(out,row.second.surface);ordinary_surface_alias(out,row.second.cache);}
    for(const auto& bank:graph.scene_sources){count(out,bank.size(),maximum_ordinary_slot_owners);for(const auto& row:bank){out.number(row.first,8);out.number(row.second,4);}}
    if(!graph.animations.empty() || !graph.property_animations.empty() || !graph.displayed_animations.empty()){
        count(out,graph.animations.size(),AnimeLimits{}.max_animations);
        for(const auto& anim:graph.animations){
            out.number(anim.id,4);count(out,anim.frames.size(),AnimeLimits{}.max_frames);
            for(const auto& frame:anim.frames){out.number(frame.time_ms,4);out.number(frame.owner,4);}
            out.number(anim.start_ms,4);out.number(anim.frame_time_ms,4);out.number(anim.dirty,4);
            out.number(static_cast<std::uint32_t>(anim.remaining_repeat),4);out.number(anim.cycle,8);out.number(anim.completed,1);
            out.number(bool(anim.last_now),1);if(anim.last_now)out.number(*anim.last_now,4);
        }
        count(out,graph.property_animations.size(),maximum_ordinary_slot_owners);
        for(const auto& row:graph.property_animations){out.number(row.first,4);out.number(row.second,4);}
        count(out,graph.displayed_animations.size(),2*AnimeLimits{}.max_animations);
        for(const auto id:graph.displayed_animations)out.number(id,4);
    }
}
void ordinary_graph(ValueReader& in,RuntimeSlotOrdinaryGraph* out) {
    const auto n=count(in,maximum_ordinary_slot_owners,78);if(out)out->owners.reserve(n);
    for(std::size_t i=0;i<n;++i){RuntimeSlotOrdinaryOwner row;row.id=number<std::uint32_t>(in,nullptr);row.group=boolean(in);row.current_only=boolean(in);row.shared_children=boolean(in);
        row.intermediate_format=number<unsigned>(in,nullptr);row.intermediate_enabled=boolean(in);
        for(auto& alias:row.intermediate)alias=ordinary_surface_alias(in);
        for(auto& id:row.intermediate_receivers)id=number<std::uint32_t>(in,nullptr);
        row.current=number<std::uint32_t>(in,nullptr);row.next=number<std::uint32_t>(in,nullptr);
        for(auto& bank:row.children){const auto children=count(in,maximum_ordinary_slot_owners,8);std::string previous;
            for(std::size_t j=0;j<children;++j){std::string name;text(in,&name,1024);const auto id=number<std::uint32_t>(in,nullptr);
                if(j && name<=previous)invalid("ordinary named child order is not canonical");previous=name;bank.emplace(std::move(name),id);}}
        row.threshold=number<std::uint32_t>(in,nullptr);for(auto& value:row.drag_area)value=scalar(in);row.surface_width=number<unsigned>(in,nullptr);row.surface_height=number<unsigned>(in,nullptr);
        if(boolean(in))row.filled_alpha=static_cast<std::uint8_t>(in.number(1));if(out)out->owners.push_back(std::move(row));}
    for(unsigned kind=0;kind<2;++kind){const auto entries=count(in,maximum_ordinary_slot_owners*2,12);std::uint64_t previous=0;
        for(std::size_t i=0;i<entries;++i){const auto key=in.number(8);const auto value=number<std::uint32_t>(in,nullptr);if(!key || key<=previous)invalid("ordinary placement/target map is not canonical");previous=key;if(out)(kind?out->tween_targets:out->placements).emplace(key,value);}}
    const auto links=count(in,maximum_ordinary_slot_owners,8);std::uint32_t previous=0;
    for(std::size_t i=0;i<links;++i){const auto key=number<std::uint32_t>(in,nullptr),value=number<std::uint32_t>(in,nullptr);if(!key || key<=previous)invalid("ordinary backlink map is not canonical");previous=key;if(out)out->backlinks.emplace(key,value);}
    const auto sources=count(in,PortableImageLimits::maximum_images,24);if(out)out->sources.reserve(sources);
    for(std::size_t i=0;i<sources;++i){RuntimeSlotSourceOwner row{number<std::uint32_t>(in,nullptr),in.number(8),number<unsigned>(in,nullptr),in.number(8)};if(out)out->sources.push_back(row);}
    const auto receivers=count(in,maximum_ordinary_slot_owners,8);if(out)out->intermediate_receivers.reserve(receivers);
    for(std::size_t i=0;i<receivers;++i){RuntimeSlotIntermediateReceiver row{number<std::uint32_t>(in,nullptr),number<std::uint32_t>(in,nullptr)};if(out)out->intermediate_receivers.push_back(row);}
    const auto properties=count(in,maximum_ordinary_slot_owners,34);previous=0;
    for(std::size_t i=0;i<properties;++i){const auto id=number<std::uint32_t>(in,nullptr);RuntimeSlotPropertySources row;row.node=number<std::uint32_t>(in,nullptr);row.surface=ordinary_surface_alias(in);row.cache=ordinary_surface_alias(in);
        if(!id || id<=previous)invalid("ordinary Source property map is not canonical");previous=id;if(out)out->property_sources.emplace(id,row);}
    for(unsigned bank=0;bank<2;++bank){const auto refs=count(in,maximum_ordinary_slot_owners,12);std::uint64_t last=0;
        for(std::size_t i=0;i<refs;++i){const auto id=in.number(8);const auto source=number<std::uint32_t>(in,nullptr);if(!id || id<=last)invalid("ordinary Scene Source map is not canonical");last=id;if(out)out->scene_sources[bank].emplace(id,source);}}
    if(in.remaining()){
        const auto anims=count(in,AnimeLimits{}.max_animations,34);
        if(!anims)invalid("empty ordinary bound animation tail");
        if(out)out->animations.reserve(anims);
        for(std::size_t i=0;i<anims;++i){
            RuntimeSlotBoundAnimation row;row.id=number<std::uint32_t>(in,nullptr);
            const auto frames=count(in,AnimeLimits{}.max_frames,8);row.frames.reserve(frames);
            std::uint32_t prev_time=0;
            for(std::size_t j=0;j<frames;++j){
                const auto time_ms=number<std::uint32_t>(in,nullptr),owner_id=number<std::uint32_t>(in,nullptr);
                if(j && time_ms<=prev_time)invalid("ordinary bound animation frame times are not canonical");
                prev_time=time_ms;row.frames.push_back({time_ms,owner_id});
            }
            row.start_ms=number<std::uint32_t>(in,nullptr);row.frame_time_ms=number<std::uint32_t>(in,nullptr);row.dirty=number<std::uint32_t>(in,nullptr);
            row.remaining_repeat=integer(in);row.cycle=in.number(8);row.completed=boolean(in);
            if(boolean(in))row.last_now=number<std::uint32_t>(in,nullptr);
            if(out)out->animations.push_back(std::move(row));
        }
        const auto prop_anims=count(in,maximum_ordinary_slot_owners,8);previous=0;
        for(std::size_t i=0;i<prop_anims;++i){
            const auto key=number<std::uint32_t>(in,nullptr),value=number<std::uint32_t>(in,nullptr);
            if(!key || key<=previous)invalid("ordinary property animation map is not canonical");
            previous=key;if(out)out->property_animations.emplace(key,value);
        }
        const auto displayed=count(in,2*AnimeLimits{}.max_animations,4);
        if(out)out->displayed_animations.reserve(displayed);
        for(std::size_t i=0;i<displayed;++i){const auto id=number<std::uint32_t>(in,nullptr);if(out)out->displayed_animations.push_back(id);}
    }
}
std::size_t ordinary_sources_policy(const RuntimeSlotState& state,RuntimeSlotLimits limits) {
    const auto& graph=state.views.ordinary;
    bound(graph.sources.size(),PortableImageLimits::maximum_images);
    bound(graph.property_sources.size(),maximum_ordinary_slot_owners);
    std::set<RuntimeSlotSourceId> used;
    std::set<PortableImageId> source_images;
    const auto image=[&](PortableImageId id)->const PortableImage& {
        const auto found=std::find_if(state.images.images.begin(),state.images.images.end(),[&](const auto& row){return row.id==id;});
        if(!id || found==state.images.images.end())invalid("ordinary Source references an absent image");return *found;
    };
    for(std::size_t i=0;i<graph.sources.size();++i){const auto& row=graph.sources[i];
        if(row.id!=i+1 || !row.captured_revision || (row.format!=1 && row.format!=2))invalid("ordinary Source identity/format/revision is invalid");
        const auto& pixels=image(row.image);
        if(pixels.source!=PortableImageSource::rgba || !source_images.insert(row.image).second)
            invalid("ordinary mutable Sources require unique intrinsic pixel owners");
        if(pixels.texture_alpha==TextureAlphaRole::rgbx_padding && row.format!=1)
            invalid("ordinary RGBA Source cannot reinterpret RGBX padding");
    }
    const auto source=[&](RuntimeSlotSourceId id)->const RuntimeSlotSourceOwner& {
        if(!id || id>graph.sources.size() || graph.sources[id-1].id!=id)invalid("ordinary Source reference has no actual catalog owner");used.insert(id);return graph.sources[id-1];
    };
    const auto alias=[&](const RuntimeSlotSurfaceAlias& value)->PortableImageId {
        if(static_cast<unsigned>(value.availability)>2
            || (value.availability==LayerSurfaceAvailability::available)!=(bool(value.image)||bool(value.source))
            || (value.image && value.source))invalid("ordinary Surface alias lacks its exclusive actual image/Source role");
        if(value.image){(void)image(value.image);return value.image;}
        return value.source?source(value.source).image:PortableImageId{0};
    };
    std::set<RuntimeSlotPropertyId> properties;
    bound(graph.intermediate_receivers.size(),maximum_ordinary_slot_owners);
    std::set<std::uint32_t> used_receivers;
    std::set<RuntimeSlotPropertyId> receiver_properties;
    for(std::size_t i=0;i<graph.intermediate_receivers.size();++i){const auto& receiver=graph.intermediate_receivers[i];
        if(receiver.id!=i+1)invalid("ordinary intermediate receiver IDs are not canonical");
        if(!receiver_properties.insert(receiver.property).second
            || std::any_of(graph.owners.begin(),graph.owners.end(),[&](const auto& owner){return owner.current==receiver.property || owner.next==receiver.property;}))
            invalid("distinct ordinary/GPU receivers cannot fabricate a shared GPU property");
        const auto& cell=resident_property_reference(state,receiver.property);
        if(!cell.detached || !cell.live.empty() || graph.backlinks.count(receiver.property))invalid("ordinary intermediate requires its actual private GPU property");
        const auto& node=cell.detached->scene.nodes.at(0);
        if((node.kind!=SceneNodeKind::group && node.kind!=SceneNodeKind::image) || node.logical_envelope || node.intermediate.enabled || node.shader)
            invalid("ordinary intermediate receiver carries an unsupported execution recipe");
        properties.insert(receiver.property);
    }
    for(const auto& owner:graph.owners){properties.insert(owner.current);properties.insert(owner.next);
        for(const auto& value:owner.intermediate){(void)alias(value);
            if(!owner.group && (owner.intermediate_enabled || value.availability!=LayerSurfaceAvailability::unsupported || value.image || value.source))
                invalid("ordinary leaf carries Group warm state");}}
    for(const auto& owner:graph.owners){
        if(bool(owner.intermediate_receivers[0])!=bool(owner.intermediate_receivers[1]))invalid("ordinary intermediate receiver pair is incomplete");
        for(unsigned bank=0;bank<2;++bank){const auto id=owner.intermediate_receivers[bank];if(!id)continue;
            if(!owner.group || !owner.intermediate_enabled || id>graph.intermediate_receivers.size())invalid("ordinary receiver has no selected enabled Group consumer");
            used_receivers.insert(id);const auto property=graph.intermediate_receivers[id-1].property;
            const auto refs=graph.property_sources.find(property);if(refs==graph.property_sources.end())invalid("ordinary intermediate property lacks its Source recipe");
            const auto& actual=refs->second.surface;const auto& expected=owner.intermediate[bank];
            if(actual.availability!=expected.availability || actual.image!=expected.image || actual.source!=expected.source)
                invalid("ordinary Group metadata differs from its actual GPU receiver Source");
            if(actual.availability==LayerSurfaceAvailability::unsupported || actual.image)invalid("ordinary GPU intermediate requires absent or mutable Source surface");
        }
    }
    if(used_receivers.size()!=graph.intermediate_receivers.size())invalid("ordinary intermediate catalog has an unreferenced receiver");
    for(const auto property:properties)if(!graph.property_sources.count(property))invalid("ordinary wrapper property Source recipe is missing");
    std::set<std::pair<PortableSceneNodeId,bool>> referenced_scenes;
    for(const auto& item:graph.property_sources){
        const auto& cell=resident_property_reference(state,item.first);const auto& row=item.second;
        if(!properties.count(item.first)){
            if(cell.detached || cell.live.empty() || (!row.node && !row.surface.source && !row.cache.source))
                invalid("standalone Source recipe requires its real installed ordinary property");
        }
        const auto surface_image=alias(row.surface),cache_image=alias(row.cache);
        const auto check_node=[&](const PortableSceneNode& node){
            if(node.logical_envelope)invalid("ordinary Source recipe cannot replace a specialized content owner");
            if(row.node){const auto& backing=source(row.node);if(node.kind!=SceneNodeKind::image || node.image!=backing.image || node.surface_format!=backing.format)
                    invalid("ordinary Source differs from its captured Scene sample");}
            if(node.kind==SceneNodeKind::image && (row.surface.availability!=LayerSurfaceAvailability::available
                || row.surface.source!=row.node || surface_image!=node.image))invalid("ordinary image property lost its real Surface Source alias");
        };
        if(cell.detached){check_node(cell.detached->scene.nodes.at(0));
            if(cell.detached->surface!=row.surface.availability || cell.detached->cache!=row.cache.availability
                || cell.detached->surface_image!=surface_image || cell.detached->cache_image!=cache_image)
                invalid("detached ordinary Surface value differs from its selected Source recipe");}
        for(const auto& at:cell.live){const auto& scene=state.scenes[at.next?1:0];const auto found=std::find_if(scene.nodes.begin(),scene.nodes.end(),[&](const auto& node){return node.id==at.node;});
            if(found==scene.nodes.end())invalid("ordinary Source property has no live Scene node");check_node(*found);
            const auto& bank=graph.scene_sources[at.next?1:0];const auto ref=bank.find(at.node);
            if(bool(row.node)!=(ref!=bank.end()) || (row.node && ref->second!=row.node))invalid("ordinary Scene placement and property select different Source owners");
            if(row.node)referenced_scenes.emplace(at.node,at.next);
        }
    }
    for(unsigned bank=0;bank<2;++bank){bound(graph.scene_sources[bank].size(),maximum_ordinary_slot_owners);
        for(const auto& item:graph.scene_sources[bank])if(!referenced_scenes.count({item.first,bool(bank)}))
            invalid("ordinary Scene Source has no selected actual property/placement producer");}
    if(used.size()!=graph.sources.size())invalid("ordinary Source catalog contains an unreferenced mutable owner");
    std::size_t bytes=graph.sources.size()*sizeof(RuntimeSlotSourceOwner);
    bytes=add(bytes,graph.intermediate_receivers.size()*sizeof(RuntimeSlotIntermediateReceiver),view_limit(limits));
    bytes=add(bytes,graph.property_sources.size()*(sizeof(decltype(graph.property_sources)::value_type)+4*sizeof(void*)),view_limit(limits));
    for(const auto& bank:graph.scene_sources)bytes=add(bytes,bank.size()*(sizeof(std::pair<const PortableSceneNodeId,RuntimeSlotSourceId>)+4*sizeof(void*)),view_limit(limits));
    return bytes;
}
void ordinary_graph_policy(const RuntimeSlotState& state,RuntimeSlotLimits limits) {
    const auto& graph=state.views.ordinary;
    const bool source_graph=!graph.intermediate_receivers.empty() || !graph.sources.empty() || !graph.property_sources.empty() || !graph.scene_sources[0].empty() || !graph.scene_sources[1].empty()
        || !graph.animations.empty() || !graph.property_animations.empty() || !graph.displayed_animations.empty();
    if(state.views.version<4 && (!graph.owners.empty() || !graph.placements.empty() || !graph.tween_targets.empty() || !graph.backlinks.empty() || source_graph))invalid("legacy Views cannot carry actual ordinary owner graph");
    bound(graph.owners.size(),maximum_ordinary_slot_owners);
    bound(graph.animations.size(),AnimeLimits{}.max_animations);
    bound(graph.property_animations.size(),maximum_ordinary_slot_owners);
    bound(graph.displayed_animations.size(),2*AnimeLimits{}.max_animations);
    if(graph.owners.empty() && (!graph.placements.empty() || !graph.tween_targets.empty() || !graph.backlinks.empty() || !graph.animations.empty() || !graph.property_animations.empty() || !graph.displayed_animations.empty()))
        invalid("ordinary wrapper references require their actual owner catalog");
    std::size_t storage=add(graph.owners.size()*sizeof(RuntimeSlotOrdinaryOwner),ordinary_sources_policy(state,limits),view_limit(limits));
    storage=add(storage,(graph.placements.size()+graph.tween_targets.size()+graph.backlinks.size()+graph.property_animations.size())*(sizeof(std::pair<std::uint64_t,std::uint32_t>)+3*sizeof(void*)),view_limit(limits));
    storage=add(storage,graph.animations.size()*sizeof(RuntimeSlotBoundAnimation)+graph.displayed_animations.size()*sizeof(RuntimeSlotPropertyId),view_limit(limits));
    for(const auto& anim:graph.animations)storage=add(storage,anim.frames.size()*sizeof(RuntimeSlotBoundAnimationFrame),view_limit(limits));
    for(const auto& row:graph.owners)for(const auto& bank:row.children)for(const auto& child:bank){storage=add(storage,sizeof(std::map<std::string,std::uint32_t>::value_type)+3*sizeof(void*)+child.first.size(),view_limit(limits));}
    const auto owner=[&](std::uint32_t id)->const RuntimeSlotOrdinaryOwner&{if(!id || id>graph.owners.size() || graph.owners[id-1].id!=id)invalid("ordinary owner reference has no canonical recipe");return graph.owners[id-1];};
    const auto node=[&](const RuntimeSlotPropertyCell& cell)->PortableSceneNode {
        if(cell.detached)return cell.detached->scene.nodes.at(0);
        const auto at=cell.live.at(0);for(const auto& n:state.scenes[at.next?1:0].nodes)if(n.id==at.node)return n;
        invalid("ordinary property has no Scene value");return {};};
    std::set<std::uint32_t> reachable;
    std::vector<std::uint32_t> active;
    std::function<void(std::uint32_t,std::size_t)> visit=[&](std::uint32_t id,std::size_t depth){
        if(depth>64 || std::find(active.begin(),active.end(),id)!=active.end())invalid("ordinary strong owner graph is cyclic or too deep");
        if(reachable.count(id))return;const auto& row=owner(id);active.push_back(id);
        for(auto property:{row.current,row.next}){const auto link=graph.backlinks.find(property);if(link!=graph.backlinks.end() && link->second!=id)visit(link->second,depth+1);}
        for(const auto& bank:row.children)for(const auto& child:bank)visit(child.second,depth+1);
        active.pop_back();reachable.insert(id);
    };
    for(std::size_t i=0;i<graph.owners.size();++i){const auto& row=graph.owners[i];if(row.id!=i+1)invalid("ordinary owner IDs are not canonical");
        if(row.intermediate_format!=1 && row.intermediate_format!=2)invalid("ordinary Group format is outside its existing consumer");
        if(!row.group && row.intermediate_format!=2)invalid("ordinary leaf carries Group format metadata");
        if(row.shared_children && row.children[0]!=row.children[1])invalid("shared child selector has different member values");
        for(auto property:{row.current,row.next}){const auto& cell=resident_property_reference(state,property);const auto value=node(cell);
            const auto backlink=graph.backlinks.find(property);
            if(value.logical_envelope)invalid("ordinary graph cannot fabricate a specialized content owner");
            if(row.group){if(value.kind!=SceneNodeKind::group || backlink==graph.backlinks.end() || !owner(backlink->second).group)invalid("ordinary Group lacks its supported real backlink");}
            else if(value.kind==SceneNodeKind::group || backlink!=graph.backlinks.end())invalid("ordinary leaf was fabricated as Group");}
        if(!row.group && (row.shared_children || !row.children[0].empty() || !row.children[1].empty()))invalid("ordinary leaf has Group membership");
        for(const auto& bank:row.children)for(const auto& child:bank){(void)owner(child.second);}
        for(auto v:row.drag_area)finite(v);
    }
    for(std::size_t i=0;i<graph.animations.size();++i){
        const auto& anim=graph.animations[i];
        if(anim.id!=i+1)invalid("ordinary bound animation IDs are not canonical");
        if(anim.frames.empty() || anim.frames.size()>AnimeLimits{}.max_frames)invalid("ordinary bound animation frame table is empty or exceeds bound");
        if((anim.dirty&~7U) || anim.remaining_repeat<-1 || anim.frames.front().time_ms!=0 || !anim.frames.front().owner)
            invalid("ordinary bound animation timing or key-zero frame is invalid");
        bool selected_found=false;
        for(std::size_t j=0;j<anim.frames.size();++j){
            const auto& frame=anim.frames[j];
            if(j && frame.time_ms<=anim.frames[j-1].time_ms)invalid("ordinary bound animation frame times are not canonical");
            if(frame.time_ms==anim.frame_time_ms && frame.owner)selected_found=true;
            if(frame.owner){
                const auto& frame_owner=owner(frame.owner);
                if(frame_owner.group || frame_owner.current!=frame_owner.next)
                    invalid("ordinary bound animation frame requires a current-only leaf owner");
                const auto& frame_cell=resident_property_reference(state,frame_owner.current);
                if(!frame_cell.detached || !frame_cell.live.empty() || graph.backlinks.count(frame_owner.current))
                    invalid("ordinary bound animation frame property must be detached");
                const auto& frame_node=frame_cell.detached->scene.nodes.at(0);
                if(frame_node.kind!=SceneNodeKind::image || frame_node.logical_envelope || frame_node.shader)
                    invalid("ordinary bound animation frame requires an ordinary image node");
                visit(frame.owner,0);
            }
        }
        if(!selected_found)invalid("ordinary bound animation selected frame is missing or terminal");
    }
    std::set<RuntimeSlotPropertyId> ordinary_properties;
    for(const auto& row:graph.owners){ordinary_properties.insert(row.current);ordinary_properties.insert(row.next);}
    for(const auto& property:graph.property_sources)ordinary_properties.insert(property.first);
    for(const auto& property:graph.property_animations)ordinary_properties.insert(property.first);
    std::map<RuntimeSlotEventCellId,RuntimeSlotPropertyId> event_properties;
    for(const auto& cell:state.views.properties){
        const auto found=event_properties.emplace(cell.event,cell.id);
        if(!found.second && found.first->second!=cell.id)found.first->second=0;
    }
    for(const auto property:ordinary_properties){
        const auto& cell=resident_property_reference(state,property);
        if(event_properties.at(cell.event)!=property)
            invalid("ordinary distinct property cells cannot share one cloned EventHolder");
        std::set<std::pair<PortableSceneNodeId,bool>> locators;
        for(const auto& at:cell.live)locators.emplace(at.node,at.next);
        const auto& event=resident_event_reference(state,cell.event);
        for(const auto& at:event.live)if(!locators.count({at.node,at.next}))
            invalid("ordinary EventHolder has a live producer outside its actual property cell");
    }
    std::set<std::uint32_t> used_animations;
    for(const auto& item:graph.property_animations){
        if(!item.second || item.second>graph.animations.size())invalid("ordinary property animation references absent animation");
        used_animations.insert(item.second);
        if(graph.property_sources.count(item.first) || graph.backlinks.count(item.first)
            || std::any_of(graph.owners.begin(),graph.owners.end(),[&](const auto& row){return row.current==item.first || row.next==item.first;}))
            invalid("ordinary bound animation property conflicts with another producer");
        const auto& cell=resident_property_reference(state,item.first);
        if(cell.detached || cell.live.empty())invalid("ordinary bound animation property requires live placement");
        for(const auto& at:cell.live){
            if(graph.placements.count(at.node) || state.extras.message_roots.count(at.node) || state.extras.history.bound_root==at.node)
                invalid("ordinary bound animation placement conflicts with another owner");
            const auto& scene=state.scenes[at.next?1:0];
            const auto n=std::find_if(scene.nodes.begin(),scene.nodes.end(),[&](const auto& node){return node.id==at.node;});
            if(n==scene.nodes.end() || n->kind!=SceneNodeKind::group || !n->logical_envelope
                || n->logical_envelope->kind!=SceneLogicalEnvelopeKind::anime_key0)
                invalid("ordinary bound animation placement lacks its anime_key0 Scene group");
        }
    }
    if(used_animations.size()!=graph.animations.size())invalid("ordinary bound animation catalog contains an unreferenced animation");
    std::set<std::uint32_t> displayed_animation_owners;
    for(const auto prop_id:graph.displayed_animations){
        const auto found=graph.property_animations.find(prop_id);
        if(found==graph.property_animations.end())invalid("displayed animation lease references a non-Animation property");
        if(!displayed_animation_owners.insert(found->second).second)invalid("displayed animation leases duplicate one Animation owner");
    }
    for(const auto& link:graph.backlinks){
        (void)resident_property_reference(state,link.first);
        if(std::none_of(graph.owners.begin(),graph.owners.end(),[&](const auto& row){return row.group && (row.current==link.first || row.next==link.first);}))
            invalid("ordinary backlink mutates a property outside its selected Group recipe");
        if(!owner(link.second).group)invalid("ordinary backlink points to non-Group");
    }
    for(const auto& placement:graph.placements){const auto& row=owner(placement.second);bool found=false;
        if(state.extras.message_roots.count(placement.first) || state.extras.history.bound_root==placement.first)invalid("ordinary recipe selects a specialized runtime owner");
        const auto in_scene=[&](unsigned bank){return std::any_of(state.scenes[bank].nodes.begin(),state.scenes[bank].nodes.end(),[&](const auto& n){return n.id==placement.first;});};
        if(in_scene(0) && in_scene(1) && ((row.current!=row.next)!=bool(state.extras.forked_layer_states.count(placement.first))))invalid("ordinary property selector differs from actual fork bookkeeping");
        for(unsigned bank=0;bank<2;++bank){const auto n=std::find_if(state.scenes[bank].nodes.begin(),state.scenes[bank].nodes.end(),[&](const auto& n){return n.id==placement.first;});if(n==state.scenes[bank].nodes.end())continue;found=true;
            const auto property=bank?row.next:row.current;const auto& cell=resident_property_reference(state,property);
            if(std::none_of(cell.live.begin(),cell.live.end(),[&](const auto& at){return at.node==placement.first && at.next==bool(bank);}))invalid("ordinary placement differs from its actual selected property");
            if(row.group){std::map<std::string,std::uint32_t> children;for(const auto& child:state.layer_trees[bank].entries)if(child.parent==placement.first){const auto actual=graph.placements.find(child.id);if(actual==graph.placements.end())invalid("ordinary child has no actual recipe");children.emplace(child.name.substr(child.name.rfind('.')==std::string::npos?0:child.name.rfind('.')+1),actual->second);}if(children!=row.children[bank])invalid("ordinary named membership differs from real installed children");}
        }if(!found)invalid("ordinary placement has no Scene producer");visit(placement.second,0);}
    for(const auto& target:graph.tween_targets){if(!target.first)invalid("zero ordinary captured target");(void)owner(target.second);
        if(!reachable.count(target.second))invalid("captured ordinary target lacks a reconstructed actual strong owner lease");
        const auto place=graph.placements.find(target.first);if(place!=graph.placements.end() && place->second!=target.second)invalid("ordinary captured key identifies another installed wrapper");}
    if(reachable.size()!=graph.owners.size())invalid("ordinary catalog contains an unreferenced owner");
    // Aliased placements retain one property value. Ordering is per placement;
    // all other Scene values, logical transforms and event cells must agree.
    for(const auto& cell:state.views.properties){bool used=graph.property_sources.count(cell.id)!=0 || graph.property_animations.count(cell.id)!=0;for(const auto& row:graph.owners)used|=row.current==cell.id || row.next==cell.id;if(!used || cell.live.size()<2)continue;
        std::string expected;for(const auto& at:cell.live){PortableSceneState one;one.version=PortableSceneState::current_version;for(const auto& n:state.scenes[at.next?1:0].nodes)if(n.id==at.node){auto copy=n;copy.id=1;copy.parent=0;copy.sequence=1;copy.properties.z=0;copy.properties.sibling_name.clear();copy.properties.sibling_kind=SiblingKeyKind::numeric;one.nodes.push_back(std::move(copy));}one.next_sequence=2;
            const auto& selected=one.nodes.at(0);
            for(const auto& mask:state.scenes[at.next?1:0].masks)
                if(mask.id==selected.ordinary_mask || mask.id==selected.intermediate.mask)one.masks.push_back(mask);
            if(selected.shader)for(const auto& program:state.scenes[at.next?1:0].programs)
                if(program.id==selected.shader->program)one.programs.push_back(program);
            const auto& interaction=state.extras.interactions[at.next?1:0].at(at.node);
            auto bytes=encode_portable_scene_state(one,limits.scene);bytes+=encoded(limits.extras_bytes,[&](auto& writer){transform(writer,interaction.transform);writer.number(static_cast<std::uint32_t>(interaction.color_multiply),4);});
            if(expected.empty())expected=std::move(bytes);else if(bytes!=expected)invalid("ordinary shared property placements disagree on their actual value");}}
}
