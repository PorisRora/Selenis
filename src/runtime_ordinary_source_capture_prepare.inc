// SPDX-License-Identifier: GPL-3.0-or-later
// Process-local source qualification for the selected Views4 ordinary recipe.
// No display, provider, cache publication or live property write occurs here.
using RuntimeSlotPreparedSources=std::map<RuntimeSlotSourceId,SurfaceSource>;
struct RuntimeSlotSourceCapture {
    RuntimeSlotOrdinaryGraph& graph;
    PortableImageCapture& images;
    std::vector<SurfaceSource> owners;
    std::vector<SurfaceSourceSample> samples;
    bool sealed=false;
    std::function<void(std::size_t)> charge;
    RuntimeSlotSourceCapture(RuntimeSlotOrdinaryGraph& value,PortableImageCapture& image_values,std::function<void(std::size_t)> admission={})
        :graph(value),images(image_values),charge(std::move(admission)) {}
    RuntimeSlotSourceId reference(const SurfaceSource& source) {
        if(!source)return 0;
        for(std::size_t i=0;i<owners.size();++i)if(owners[i]->same_owner(*source))return static_cast<RuntimeSlotSourceId>(i+1);
        if(sealed)throw std::logic_error("slot Source was not qualified before image provenance capture");
        if(owners.size()>=PortableImageLimits::maximum_images)throw std::length_error("slot Source catalog exceeds its actual owner bound");
        if(source->editing())throw std::logic_error("slot cannot capture unfinished Source editing");
        const auto sample=source->sample();
        if(!sample.rgba || (sample.format!=SurfaceSourceFormat::rgbx && sample.format!=SurfaceSourceFormat::rgba))
            throw std::logic_error("slot Source recipe requires actual RGBX/RGBA storage");
        for(const auto& previous:samples)if(previous.rgba==sample.rgba)
            throw std::logic_error("selected Source recipe does not yet support distinct mutable owners sharing one pixel backing");
        if(charge){
            // Live backing is already owned by the old Runtime. Capture retains
            // an intrinsic DTO copy plus the final images() snapshot copy.
            charge(sample.rgba->pixels.size());charge(sample.rgba->pixels.size());
            charge(4*(sizeof(RuntimeSlotSourceOwner)+sizeof(SurfaceSource)+sizeof(SurfaceSourceSample)+sizeof(PortableImage)+8*sizeof(void*)));
        }
        const auto image=images.add(sample.rgba); // Intrinsic bytes, before any resource provenance can win.
        const auto id=static_cast<RuntimeSlotSourceId>(owners.size()+1);
        graph.sources.push_back({id,image,unsigned(sample.format),sample.revision});
        owners.push_back(source);samples.push_back(sample);return id;
    }
    const SurfaceSourceSample& sample(const SurfaceSource& source) {
        const auto id=reference(source);if(!id)throw std::invalid_argument("empty slot Source sample");
        const auto& value=samples.at(id-1);
        if(source->editing() || source->revision()!=value.revision)
            throw std::logic_error("Source changed during serial slot capture");
        return value;
    }
    RuntimeSlotSurfaceAlias alias(const LayerSurfaceAlias& value) {
        RuntimeSlotSurfaceAlias out;out.availability=value.availability;
        if(value.image)out.image=images.add(value.image);
        if(value.source_owner)out.source=reference(value.source_owner);
        return out;
    }
    SceneNode node(SceneNode value) {
        if(value.source_owner){const auto& held=sample(value.source_owner);
            value.image=held.rgba;value.surface_format=unsigned(held.format);value.source_owner.reset();}
        // Execution caches are reconstructed cold. Logical intermediate extent
        // and the completed matrix value are archived by the existing Scene wire.
        value.intermediate_allocation.reset();value.ordinary_cache.reset();
        return value;
    }
    void property(RuntimeSlotPropertyId id,const LayerPropertyValue& value) {
        if(value.animation_state || graph.property_sources.count(id))return;
        if(charge)charge(sizeof(decltype(graph.property_sources)::value_type)+4*sizeof(void*));
        RuntimeSlotPropertySources row;row.node=reference(value.node.source_owner);
        row.surface=alias(value.surface);row.cache=alias(value.cache);
        graph.property_sources.emplace(id,std::move(row));
    }
    PortableSceneState scene(const Scene& source,PortableSceneCaptureBindings& bindings,
            PortableSceneLimits limits,const std::set<SceneNodeId>& ui_nodes,
            std::map<PortableSceneNodeId,RuntimeSlotSourceId>* source_refs=nullptr) {
        auto snapshot=source.export_checkpoint();
        std::map<SceneNodeId,RuntimeSlotSourceId> references;
        for(auto& entry:snapshot.nodes){if(entry.node.source_owner)references.emplace(entry.id,reference(entry.node.source_owner));entry.node=node(std::move(entry.node));}
        Scene projected;auto edit=projected.stage_preserved_edit({},snapshot.nodes,snapshot.next_sequence);
        if(!projected.commit_edit(std::move(edit)))throw std::logic_error("private slot Scene projection became stale");
        auto result=export_portable_scene_state(projected,images,bindings,limits,{},ui_nodes);
        if(source_refs)for(const auto& ref:references){if(charge)charge(sizeof(decltype(references)::value_type)+4*sizeof(void*));source_refs->emplace(bindings.nodes.at(ref.first),ref.second);}
        return result;
    }
};
LayerSurfaceAlias prepared_runtime_slot_surface(const RuntimeSlotSurfaceAlias& value,
        const PortableImageBindings& images,const RuntimeSlotPreparedSources& sources) {
    LayerSurfaceAlias result;result.availability=value.availability;
    if(value.image)result.image=images.at(value.image);
    if(value.source)result.source_owner=sources.at(value.source);
    return result;
}
void reconnect_runtime_slot_scene_sources(Scene& scene,
        const std::map<PortableSceneNodeId,RuntimeSlotSourceId>& references,
        const PortableSceneBindings& nodes,const RuntimeSlotPreparedSources& sources) {
    for(const auto& item:references){const auto id=nodes.nodes.at(item.first);auto value=scene.node(id);
        value.image.reset();value.source_owner=sources.at(item.second);value.surface_format=unsigned(value.source_owner->format());
        scene.update(id,std::move(value));}
}
RuntimeSlotPreparedSources prepare_runtime_slot_sources(const RuntimeSlotOrdinaryGraph& graph,
        PortableImageBindings& images,SurfaceCache& surfaces,const std::function<void(std::size_t)>& reserve_extra) {
    RuntimeSlotPreparedSources result;
    for(const auto& row:graph.sources){const auto image=images.at(row.image);
        const auto before=surfaces.diagnostics().stats.reserved_source_metadata_bytes;
        auto output=surfaces.prepare_source_output(image->width,image->height,static_cast<SurfaceSourceFormat>(row.format),image->pixels.size());
        const auto after=surfaces.diagnostics().stats.reserved_source_metadata_bytes;
        if(after<before)throw std::logic_error("isolated Source output metadata reservation regressed");
        // The public manager ledger includes both its real Source allocation
        // and prepared-output token. Charge that exact increment before pixels
        // or Source construction, without copying private implementation sizes.
        reserve_extra(after-before);
        RgbaImage copied(*image);
        if(copied.pixels.capacity()>image->pixels.size())reserve_extra(copied.pixels.capacity()-image->pixels.size());
        auto source=output.commit(std::move(copied));
        // The archive revision is provenance, not authority in the new Runtime.
        // Rebind the same ImageID to this actual fresh mutable owner's backing.
        images.rebind(row.image,source->rgba_image());result.emplace(row.id,std::move(source));
    }
    return result;
}
