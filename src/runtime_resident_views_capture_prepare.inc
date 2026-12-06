// SPDX-License-Identifier: GPL-3.0-or-later
// PRIVATE Runtime slot join helpers. Caller supplies the true frozen source /
// fresh isolated environment and the existing joint peak admission callback.
struct RuntimeSlotPreparedViewText {
    std::shared_ptr<TextLayers> text;
    std::map<PortableTextOwnerId,TextOwnerId> owners;
};
using RuntimeSlotPreparedViewTexts=std::map<std::uint32_t,RuntimeSlotPreparedViewText>;
struct RuntimeSlotViewTextCapture {
    struct Container {std::shared_ptr<TextLayers> text;std::uint32_t id;PortableTextCaptureBindings bindings;};
    std::vector<Container> held;
    RuntimeSlotViews& values;
    PortableImageCapture& images;
    const FreeTypeFont* fonts;
    TextLayersLimits limits;
    RuntimeSlotViewTextCapture(std::shared_ptr<TextLayers> primary,const PortableTextCaptureBindings& bindings,
        RuntimeSlotViews& views,PortableImageCapture& catalog,const FreeTypeFont* service,TextLayersLimits policy)
        : values(views),images(catalog),fonts(service),limits(policy) {
        if(!primary || !views.containers.empty())throw std::invalid_argument("resident capture needs one actual primary Text catalog");
        held.push_back({std::move(primary),1,bindings});
    }
    RuntimeSlotTextReference reference(const std::shared_ptr<TextLayers>& text,TextOwnerId owner,std::uint64_t epoch) {
        if(!text || !text->actual_timeline().owner_page_generation(owner)
            || *text->actual_timeline().owner_page_generation(owner)!=epoch)
            throw std::logic_error("resident capture lost its actual Text receiver/CURRENT epoch");
        auto found=std::find_if(held.begin(),held.end(),[&](const auto& c){return c.text.get()==text.get();});
        if(found==held.end()){
            const auto maximum=values.version>=3?std::size_t{4095}:BacklogStore::maximum_pages+1;
            if(held.size()>maximum)throw std::length_error("resident Text container capture bound exceeded");
            PortableTextCaptureBindings bindings;auto state=export_portable_text_state(*text,images,fonts,&bindings,limits);
            const auto id=static_cast<std::uint32_t>(held.size()+1);values.containers.push_back({id,std::move(state)});
            held.push_back({text,id,std::move(bindings)});found=std::prev(held.end());
        }
        const auto mapped=found->bindings.owners.find(owner);if(mapped==found->bindings.owners.end())throw std::logic_error("resident actual owner is absent from its captured container");
        if(values.version<2)values.version=2;return {found->id,mapped->second,epoch};
    }
};
RuntimeSlotOverlayPosition capture_runtime_slot_overlay_position(const LayerPropertyView& cell,
    const std::shared_ptr<LayerPropertyOwners>& factory) {
    if(!factory || !factory->owns(cell))throw std::logic_error("resident overlay lacks its actual common property authority");
    const auto value=cell.snapshot();const auto& n=value.node;
    if(n.kind!=SceneNodeKind::group || n.bounds.x || n.bounds.y || n.bounds.width || n.bounds.height
        || n.image || n.source_owner || n.source || n.requested_source || n.source_rectangle || n.requested_source_rectangle
        || n.shader || n.ordinary_mask || n.intermediate.mask || n.logical_envelope || n.has_intermediate_allocation_state()
        || value.animation_state || value.group_backlink.lock() || !value.shader.shader.empty()
        || !value.shader.constants.empty() || !value.shader.textures.empty()
        || value.surface.image || value.surface.source_owner || value.cache.image || value.cache.source_owner
        || static_cast<unsigned>(value.surface.availability)>1 || static_cast<unsigned>(value.cache.availability)>1)
        throw std::logic_error(std::string("owned overlay position has unsupported state: ")
            + (n.has_intermediate_allocation_state() ? "completed intermediate state" : n.logical_envelope ? "logical content"
                : value.group_backlink.lock() ? "Group backlink" : value.animation_state ? "animation"
                : n.source_owner || value.surface.source_owner || value.cache.source_owner ? "mutable source"
                : n.shader || !value.shader.shader.empty() ? "shader" : "geometry or surface"));
    if(value.event_state){if(value.event_state->mutation_active())throw std::logic_error("owned overlay event cell is being mutated");const auto event=value.event_state->read();
        if(!event || event->state.previous_hit || event->state.draggable || event->state.drag_start.x!=-1 || event->state.drag_start.y!=-1
            || event->state.layer_start.x || event->state.layer_start.y)throw std::logic_error("owned overlay event cell is not the actual pristine producer");
        for(unsigned i=0;i<6;++i)if(event->callbacks[i] || event->state.callback_present[i] || !event->state.enabled[i])throw std::logic_error("owned overlay retains an unsupported event target/mode");}
    validate_scene_node(n);(void)compose_layer_transform(value.transform);
    RuntimeSlotOverlayPosition result;result.properties=n.properties;result.transform=value.transform;result.style=n.style;result.sampling=n.sampling;
    result.color_multiply=value.color_multiply;result.intermediate_enabled=n.intermediate.enabled;result.intermediate_format=n.intermediate.raw_format;
    result.intermediate_extent=n.intermediate.local_extent;result.intermediate_rectangle=n.intermediate.local_rectangle;result.surface_format=n.surface_format;
    result.surface=value.surface.availability;result.cache=value.cache.availability;return result;
}
LayerPropertyView prepare_runtime_slot_overlay_position(const RuntimeSlotOverlayPosition& p,
    const std::shared_ptr<LayerPropertyOwners>& properties) {
    if(!properties || static_cast<unsigned>(p.surface)>1 || static_cast<unsigned>(p.cache)>1 || p.color_multiply>0xffffff)
        throw std::invalid_argument("isolated overlay position lacks its actual plain common property authority");
    LayerPropertyValue value;value.node.properties=p.properties;value.node.style=p.style;value.node.sampling=p.sampling;value.node.surface_format=p.surface_format;
    value.node.intermediate.enabled=p.intermediate_enabled;value.node.intermediate.raw_format=p.intermediate_format;value.node.intermediate.local_extent=p.intermediate_extent;value.node.intermediate.local_rectangle=p.intermediate_rectangle;
    value.transform=p.transform;value.color_multiply=p.color_multiply;value.surface.availability=p.surface;value.cache.availability=p.cache;
    // Same factory creates a true new cell/default holder. No source ID or name
    // is looked up, and all template/View/resident references use this one cell.
    return properties->create(std::move(value));
}
RuntimeSlotBacklogView capture_runtime_slot_backlog_view(const BacklogViewSnapshot& saved,RuntimeSlotViewTextCapture& texts,
    RuntimeSlotTextReference source,std::optional<PortableSceneNodeId> source_root) {
    if(!saved.active || !saved.actual_template || !saved.actual_template->current_only
        || !saved.actual_template->current.same_owner(saved.actual_template->pending))
        throw std::logic_error("Backlog capture lacks the true current-only template/View producer");
    const auto& t=*saved.actual_template;validate_backlog_actual_template(t);const auto epoch=t.shadow->actual_timeline().owner_page_generation(t.message);
    if(!epoch)throw std::logic_error("Backlog shadow lacks its actual CURRENT owner");
    RuntimeSlotBacklogView result;result.options=saved.options;result.source=source;result.source_root=source_root;result.shadow=texts.reference(t.shadow,t.message,*epoch);
    result.directional=t.directional;result.font_baseline=static_cast<std::uint8_t>(t.font_baseline);
    if(saved.selected>UINT32_MAX)throw std::length_error("Backlog selected index cannot be represented");
    result.selected=static_cast<std::uint32_t>(saved.selected);result.session=saved.session;result.top=saved.top;result.scroll_minimum=saved.scroll_minimum;result.pages.reserve(saved.pages.size());
    for(const auto& p:saved.pages){RuntimeSlotBacklogPage row;row.source=p.source;row.offset=p.offset;row.height=p.height;row.materialized=p.materialized;
        if(row.materialized){row.receiver=texts.reference(p.rendered.owner,p.rendered.message,p.rendered.page_generation);row.logical_height=p.rendered.logical_height;row.voices=p.rendered.voice_spans;
            if(!p.rendered.voices.empty() && p.rendered.voice_spans.empty())throw std::logic_error("Backlog voice rectangles have no actual CURRENT Character references");}
        result.pages.push_back(std::move(row));}return result;
}
void prepare_runtime_slot_view_texts(const RuntimeSlotState& state,const PortableImageBindings& images,
    PortableTextEnvironment environment,TextLayersLimits limits,RuntimeSlotPreparedViewTexts& texts) {
    if(!texts.count(1) || !texts.at(1).text)throw std::invalid_argument("resident import needs the actual prepared primary Text owner");
    for(const auto& c:state.views.containers){if(texts.count(c.id))throw std::invalid_argument("resident Text container cannot be prepared twice");
        auto next=prepare_portable_text_layers(c.text,images,environment,limits);RuntimeSlotPreparedViewText actual{std::shared_ptr<TextLayers>(std::move(next.text)),std::move(next.owners)};
        texts.emplace(c.id,std::move(actual));}
}
const RuntimeSlotPreparedViewText& prepared_runtime_slot_view_text(const RuntimeSlotTextReference& r,
    const RuntimeSlotPreparedViewTexts& texts,TextOwnerId* actual) {
    const auto c=texts.find(r.container);if(c==texts.end() || !c->second.text)throw std::invalid_argument("resident import has no actual prepared Text container");
    const auto mapped=c->second.owners.find(r.owner);if(mapped==c->second.owners.end())throw std::invalid_argument("resident import has no actual container-local owner binding");
    const auto epoch=c->second.text->actual_timeline().owner_page_generation(mapped->second);if(!epoch || *epoch!=r.page_generation)throw std::invalid_argument("resident imported receiver CURRENT epoch differs");
    if(actual)*actual=mapped->second;return c->second;
}
// The imported Text/image/property catalogs already have their joint admission.
// Count only the additional owning View/projection values before making any.
void runtime_slot_backlog_add(std::size_t& bytes,std::size_t count,std::size_t width=1) {
    if(count && width>(std::numeric_limits<std::size_t>::max()-bytes)/count)
        throw std::length_error("isolated Backlog preparation bound overflow");
    bytes+=count*width;
}
std::size_t runtime_slot_backlog_tag_bytes(const ScriptTag& tag) {
    std::size_t bytes=0;runtime_slot_backlog_add(bytes,tag.name.capacity());runtime_slot_backlog_add(bytes,tag.source.capacity());
    for(const auto& p:tag.parameters){runtime_slot_backlog_add(bytes,1,sizeof(decltype(tag.parameters)::value_type)+3*sizeof(void*));runtime_slot_backlog_add(bytes,p.first.capacity());runtime_slot_backlog_add(bytes,p.second.capacity());}
    return bytes;
}
std::size_t runtime_slot_backlog_source_bytes(const BacklogPage& page) {
    std::size_t bytes=0;runtime_slot_backlog_add(bytes,page.annotation.capacity());runtime_slot_backlog_add(bytes,page.tags.capacity(),sizeof(ScriptTag));
    for(const auto& tag:page.tags)runtime_slot_backlog_add(bytes,runtime_slot_backlog_tag_bytes(tag));
    const auto fonts=[&](const FontStack& stack){runtime_slot_backlog_add(bytes,stack.capacity(),sizeof(FontStyle));for(const auto& f:stack){runtime_slot_backlog_add(bytes,f.face.capacity());runtime_slot_backlog_add(bytes,f.ruby_face.capacity());if(f.layout.align)runtime_slot_backlog_add(bytes,f.layout.align->capacity());}};
    fonts(page.start_fonts);if(page.native_fonts)fonts(*page.native_fonts);return bytes;
}
std::size_t runtime_slot_backlog_snapshot_bytes(const BacklogViewSnapshot& snapshot) {
    std::size_t bytes=sizeof(BacklogViewSnapshot);runtime_slot_backlog_add(bytes,snapshot.pages.capacity(),sizeof(BacklogViewPageSnapshot));
    for(const auto& page:snapshot.pages){runtime_slot_backlog_add(bytes,runtime_slot_backlog_source_bytes(page.source));const auto& r=page.rendered;
        runtime_slot_backlog_add(bytes,r.commands.capacity(),sizeof(DrawQuad));runtime_slot_backlog_add(bytes,r.voices.capacity(),sizeof(BacklogVoiceRegion));
        for(const auto& voice:r.voices)runtime_slot_backlog_add(bytes,runtime_slot_backlog_tag_bytes(voice.voice));
        runtime_slot_backlog_add(bytes,r.voice_spans.capacity(),sizeof(BacklogVoiceSpan));for(const auto& voice:r.voice_spans)runtime_slot_backlog_add(bytes,runtime_slot_backlog_tag_bytes(voice.voice));
        runtime_slot_backlog_add(bytes,r.polygons.capacity(),sizeof(TextPolygon));if(r.logical_envelope){runtime_slot_backlog_add(bytes,sizeof(SceneLogicalEnvelope));runtime_slot_backlog_add(bytes,r.logical_envelope->objects.capacity(),sizeof(SceneLogicalEnvelopeObject));}}
    return bytes;
}
struct RuntimeSlotBacklogPreparationBound {std::size_t peak=0,snapshot=0;};
RuntimeSlotBacklogPreparationBound runtime_slot_backlog_preparation_bound(const RuntimeSlotState& archive,
    const RuntimeSlotBacklogView& b,PortableSceneNodeId root,bool creates_position,
    const RuntimeSlotPreparedViewTexts& texts) {
    if(b.pages.size()>BacklogStore::maximum_pages)throw std::length_error("Backlog preflight page bound exceeded");
    std::size_t source=0,rendered=0,scratch=0,objects=0;
    const auto text_value=[&](const RuntimeSlotTextReference& ref)->const PortableTextState& {
        if(ref.container==1)return archive.text;
        const auto found=std::find_if(archive.views.containers.begin(),archive.views.containers.end(),[&](const auto& c){return c.id==ref.container;});
        if(found==archive.views.containers.end())throw std::invalid_argument("Backlog preflight lost its validated Text container");return found->text;
    };
    // Private Scene Graph stores a node, parent/sequence, children and map links.
    // SceneCheckpointNode has the extra ID field, so this is a declared upper,
    // not an assumption about native memory or a second resource/pixel charge.
    const auto graph_bytes=[&](std::size_t nodes){std::size_t bytes=sizeof(Scene);runtime_slot_backlog_add(bytes,nodes,sizeof(SceneCheckpointNode)+sizeof(std::vector<SceneNodeId>)+4*sizeof(void*));runtime_slot_backlog_add(bytes,nodes,4*sizeof(SceneNodeId));return bytes;};
    for(const auto& row:b.pages){runtime_slot_backlog_add(source,runtime_slot_backlog_source_bytes(row.source));if(!row.materialized)continue;
        if(!row.receiver)throw std::invalid_argument("Backlog preflight has no true materialized row receiver");
        TextOwnerId owner=0;const auto& actual=prepared_runtime_slot_view_text(*row.receiver,texts,&owner);const auto& value=text_value(*row.receiver);
        const auto message=std::find_if(value.text.messages.begin(),value.text.messages.end(),[&](const auto& m){return m.owner==row.receiver->owner;});
        if(message==value.text.messages.end())throw std::invalid_argument("Backlog preflight lost its local owner value");
        std::size_t glyphs=0,outgoing=0,blocks=message->blocks.size();for(const auto& block:message->blocks)runtime_slot_backlog_add(glyphs,block.glyphs.size());
        if(message->outgoing){runtime_slot_backlog_add(blocks,message->outgoing->blocks.size());for(const auto& block:message->outgoing->blocks)runtime_slot_backlog_add(outgoing,block.glyphs.size());}
        const PortableContinuousTextPage* page=nullptr;
        if(message->name){const auto p=value.pages.find(*message->name);if(p!=value.pages.end())page=&p->second;}
        else {const auto p=value.retained_layouts.find(message->owner);if(p!=value.retained_layouts.end())page=&p->second.page;}
        std::size_t observed=0,lines=0,logical_blocks=0,cells=0;
        if(page && page->observed){const auto& p=*page->observed;observed=sizeof(ObservedTextPage);lines=p.lines.size();
            runtime_slot_backlog_add(observed,p.lines.capacity(),sizeof(ObservedTextLine));runtime_slot_backlog_add(observed,p.indent_widths.capacity(),sizeof(float));runtime_slot_backlog_add(observed,p.indent_closers.capacity(),sizeof(char32_t));
            runtime_slot_backlog_add(observed,p.indent_pairs.size(),sizeof(decltype(p.indent_pairs)::value_type)+3*sizeof(void*));runtime_slot_backlog_add(observed,p.wordparts.size()+p.head.size()+p.foot.size(),sizeof(char32_t)+3*sizeof(void*));
            for(const auto& line:p.lines){runtime_slot_backlog_add(logical_blocks,line.blocks.size());runtime_slot_backlog_add(observed,line.blocks.capacity(),sizeof(ObservedTextBlock));for(const auto& block:line.blocks){runtime_slot_backlog_add(cells,block.cells.size()+block.ruby_cells.size());runtime_slot_backlog_add(observed,block.cells.capacity()+block.ruby_cells.capacity(),sizeof(ObservedTextCell));}}
        }
        // Each CURRENT cell can add Character+glyph objects. OUT only adds draw
        // commands. push_back vectors are bounded at twice their declared count.
        std::size_t logical=lines;runtime_slot_backlog_add(logical,logical_blocks);runtime_slot_backlog_add(logical,glyphs,2);runtime_slot_backlog_add(objects,logical);
        std::size_t cache=0;runtime_slot_backlog_add(cache,glyphs+outgoing,4*sizeof(DrawQuad));runtime_slot_backlog_add(cache,1,sizeof(SceneLogicalEnvelope));
        runtime_slot_backlog_add(cache,logical,2*(sizeof(SceneLogicalEnvelopeObject)+sizeof(TextPolygon)));
        runtime_slot_backlog_add(cache,row.voices.capacity(),sizeof(BacklogVoiceSpan));
        for(const auto& span:row.voices){if(span.first>span.last)throw std::invalid_argument("Backlog preflight has invalid Character interval");const auto payload=runtime_slot_backlog_tag_bytes(span.voice);runtime_slot_backlog_add(cache,payload);
            const auto hits=std::min<std::size_t>(glyphs,span.last-span.first);runtime_slot_backlog_add(cache,hits,2*(sizeof(BacklogVoiceRegion)+payload));}
        runtime_slot_backlog_add(rendered,cache);
        std::size_t work=0;runtime_slot_backlog_add(work,observed,2);runtime_slot_backlog_add(work,cells,2*sizeof(TextGlyphPosition));
        runtime_slot_backlog_add(work,logical_blocks,2*(sizeof(TextBlockLayout)+sizeof(TextBlockReceiverSnapshot)));runtime_slot_backlog_add(work,cells,4*sizeof(std::uint32_t));
        runtime_slot_backlog_add(work,message->blocks.size(),sizeof(OwnedTextBlockSnapshot));runtime_slot_backlog_add(work,glyphs,sizeof(OwnedTextGlyphSnapshot)+sizeof(std::pair<const std::uint32_t,const OwnedTextGlyphSnapshot*>)+3*sizeof(void*));
        runtime_slot_backlog_add(work,glyphs,2*sizeof(TextCharacterGeometry));runtime_slot_backlog_add(work,logical,sizeof(Affine2D));
        const auto links=value.links.find(message->owner);
        if(links!=value.links.end()) {
            runtime_slot_backlog_add(work,links->second.size(),sizeof(TextLinkCharacters));
            for(const auto& link:links->second)runtime_slot_backlog_add(work,link.characters.size(),sizeof(std::uint32_t));
        }
        std::size_t nodes=2;runtime_slot_backlog_add(nodes,blocks);runtime_slot_backlog_add(nodes,glyphs+outgoing,2);runtime_slot_backlog_add(work,graph_bytes(nodes),2);
        runtime_slot_backlog_add(work,glyphs+outgoing,4*sizeof(DrawQuad));const auto inventory=actual.text->retained_inventory_bound();runtime_slot_backlog_add(work,inventory.image_lease_slots,4*sizeof(void*));
        scratch=std::max(scratch,work);
    }
    RuntimeSlotBacklogPreparationBound result;result.snapshot=sizeof(BacklogViewSnapshot);runtime_slot_backlog_add(result.snapshot,b.pages.size(),sizeof(BacklogViewPageSnapshot));runtime_slot_backlog_add(result.snapshot,source);runtime_slot_backlog_add(result.snapshot,rendered);
    // Helper snapshot; G history + validation history + View source; final G
    // snapshot; bind_position's candidate pages. Six source and four cache
    // sets cover those actual simultaneous owning stages, plus one row's work.
    runtime_slot_backlog_add(result.peak,b.pages.size(),6*sizeof(BacklogViewPageSnapshot));runtime_slot_backlog_add(result.peak,source,6);runtime_slot_backlog_add(result.peak,rendered,4);runtime_slot_backlog_add(result.peak,scratch);
    runtime_slot_backlog_add(result.peak,1,sizeof(BacklogView)+sizeof(BacklogActualTextTemplate)+2*sizeof(BacklogActualRowConsumer));
    runtime_slot_backlog_add(result.peak,8,sizeof(BacklogActualPageProducer)+sizeof(std::shared_ptr<TextLayers>));runtime_slot_backlog_add(result.peak,b.pages.size(),2*sizeof(float));
    for(const auto& bank:b.directional)runtime_slot_backlog_add(result.peak,bank.capacity(),2*sizeof(TextAlphaTween));
    // Only rootless plain overlays allocate a new property/default event cell.
    // Use the existing common factory's declared ceiling, not a guessed layout.
    if(creates_position)runtime_slot_backlog_add(result.peak,LayerPropertyOwnerLimits{}.max_metadata_bytes);
    if(root){runtime_slot_backlog_add(result.peak,objects+b.pages.size(),4*sizeof(SceneLogicalEnvelopeObject));for(const auto& scene:archive.scenes){runtime_slot_backlog_add(result.peak,graph_bytes(scene.nodes.size()),2);for(const auto& node:scene.nodes)runtime_slot_backlog_add(result.peak,node.properties.sibling_name.capacity(),2);}}
    return result;
}
struct PreparedRuntimeSlotBacklog {
    std::shared_ptr<BacklogView> view;
    std::shared_ptr<const BacklogActualTextTemplate> text_template;
    LayerPropertyView position;
};
PreparedRuntimeSlotBacklog prepare_runtime_slot_backlog_view(const RuntimeSlotBacklogView& b,
    const RuntimeSlotTextReference& receiver,PortableSceneNodeId root,const RuntimeSlotOverlayPosition* legacy_position,
    const RuntimeSlotPreparedViewTexts& texts,std::shared_ptr<LayerPropertyOwners> properties,
    LayerPropertyView rooted_current,LayerPropertyView rooted_pending,BacklogActualPageProducer producer,
    BacklogViewAdmission admit,BacklogViewLimits limits,RuntimeSlotBacklogPreparationBound preparation,
    const std::function<bool()>& recheck,
    const std::function<PreparedBacklogRecordedPage(const BacklogPage&)>& prepare_page) {
    if(!properties || !producer || !admit)
        throw std::invalid_argument("isolated Backlog needs its real producer/environment/joint peak admission");
    LayerPropertyView position;
    if(legacy_position){
        if(root || rooted_current.valid() || rooted_pending.valid())throw std::invalid_argument("legacy overlay cannot alias an installed property");
        position=prepare_runtime_slot_overlay_position(*legacy_position,properties);
    }else {
        if(!properties->owns(rooted_current) || !rooted_current.same_owner(rooted_pending))
            throw std::invalid_argument("Backlog lacks its actual same prepared position cell");
        position=rooted_current;
    }
    if(position.transform().position.y!=b.top)throw std::invalid_argument("Backlog prepared actual position disagrees with captured Top");
    TextOwnerId message=0;const auto& shadow=prepared_runtime_slot_view_text(b.shadow,texts,&message);
    auto value=std::make_shared<BacklogActualTextTemplate>();value->shadow=shadow.text;value->message=message;value->current=position;value->pending=position;value->commonprops=properties;value->current_only=true;value->directional=b.directional;value->font_baseline=static_cast<BacklogFontBaselineScope>(b.font_baseline);
    validate_backlog_actual_template(*value);BacklogViewSnapshot snapshot;snapshot.actual_template=value;snapshot.options=b.options;snapshot.selected=b.selected;snapshot.session=b.session;snapshot.top=b.top;snapshot.scroll_minimum=b.scroll_minimum;snapshot.active=true;snapshot.pages.reserve(b.pages.size());
    for(std::size_t i=0;i<b.pages.size();++i){const auto& saved=b.pages[i];BacklogViewPageSnapshot row;row.source=saved.source;row.offset=saved.offset;row.height=saved.height;row.materialized=saved.materialized;
        if(row.materialized){if(!saved.receiver)throw std::invalid_argument("materialized Backlog row lacks its actual Text reference");TextOwnerId local=0;const auto& c=prepared_runtime_slot_view_text(*saved.receiver,texts,&local);
            row.rendered=project_backlog_text_page(c.text,local,{i,b.options.mode,b.options.viewport},saved.logical_height,saved.voices);}
        snapshot.pages.push_back(std::move(row));}
    if(runtime_slot_backlog_snapshot_bytes(snapshot)>preparation.snapshot)
        throw std::length_error("imported Backlog snapshot capacity exceeds its precredited declaration");
    // G requires all visible saved rows already materialized. The exact bound
    // Top is unchanged, so this bind neither calls the builder nor moves a row.
    auto view=prepare_backlog_actual_view(snapshot,std::move(producer),std::move(admit),limits);
    if(b.options.mode==BacklogViewMode::pages){if(!recheck || !prepare_page)throw std::invalid_argument("imported Backlog lacks actual page consumer qualification");
        TextOwnerId message=0;const auto& selected=prepared_runtime_slot_view_text(receiver,texts,&message);
        auto consumer=std::make_shared<BacklogActualRowConsumer>();consumer->text_template=value;consumer->receiver=selected.text;consumer->message=message;consumer->recheck=recheck;consumer->prepare_page=prepare_page;
        view->bind_actual_row_consumer(std::move(consumer));}
    view->bind_position(position,properties);
    std::size_t retained=view->retained_metadata_bytes();runtime_slot_backlog_add(retained,sizeof(BacklogActualTextTemplate));
    for(const auto& bank:value->directional)runtime_slot_backlog_add(retained,bank.capacity(),sizeof(TextAlphaTween));
    if(retained>preparation.peak)throw std::length_error("imported Backlog retained capacity exceeds its precredited preparation peak");
    return {std::move(view),std::move(value),std::move(position)};
}
