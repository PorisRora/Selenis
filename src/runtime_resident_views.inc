// SPDX-License-Identifier: GPL-3.0-or-later
// Included inside runtime_slot_state.cpp's existing value-codec namespace.
constexpr std::size_t maximum_view_text_containers = BacklogStore::maximum_pages + 1;
constexpr std::size_t maximum_extended_view_text_containers = 4095; // Plus the shared primary container.
constexpr std::size_t maximum_backlog_outgoing_leases = 4096;
std::size_t view_text_container_limit(std::uint32_t version) {
    return version >= 3 ? maximum_extended_view_text_containers : maximum_view_text_containers;
}
std::size_t view_limit(RuntimeSlotLimits limits) { return std::min(limits.extras_bytes,limits.slot.domain_bytes); }
#include "runtime_resident_property_codec.inc"
#include "runtime_ordinary_slot_codec.inc"
void view_tween_policy(const TextAlphaTween& spec) {
    finite(spec.delta);
    if (static_cast<unsigned>(spec.property) > static_cast<unsigned>(TextTweenProperty::rotate) || static_cast<unsigned>(spec.direction) > static_cast<unsigned>(TextAlphaDirection::to_offset)
        || static_cast<std::uint32_t>(spec.ease)>31 || spec.yoyo < -1 || spec.duration > INT32_MAX
        || (!spec.duration && !spec.observed_float_alpha)
        || (!spec.observed_float_alpha && (spec.property!=TextTweenProperty::alpha
            || spec.ease!=TextTweenEase::none || spec.yoyo || spec.entire_block || spec.random_delay))
        || (spec.observed_float_alpha && spec.glyph_delay>INT32_MAX))
        invalid("resident Backlog configuration exceeds the actual GeneralEase value domain");
}
template<class W> void view_tween(W& out,const TextAlphaTween& spec) {
    view_tween_policy(spec);out.real(spec.delta);out.number(spec.duration,4);out.number(spec.glyph_delay,4);
    out.number(static_cast<unsigned>(spec.direction),1);out.number(spec.observed_float_alpha,1);
    out.number(static_cast<unsigned>(spec.property),1);out.number(static_cast<unsigned>(spec.ease),4);
    out.number(static_cast<std::uint32_t>(spec.yoyo),4);out.number(spec.entire_block,1);out.number(spec.random_delay,1);
}
TextAlphaTween view_tween(ValueReader& in) {
    TextAlphaTween s;s.delta=real(in);s.duration=number<std::uint32_t>(in,nullptr);s.glyph_delay=number<std::uint32_t>(in,nullptr);
    s.direction=static_cast<TextAlphaDirection>(in.number(1));s.observed_float_alpha=boolean(in);
    s.property=static_cast<TextTweenProperty>(in.number(1));s.ease=static_cast<TextTweenEase>(in.number(4));
    s.yoyo=integer(in);s.entire_block=boolean(in);s.random_delay=boolean(in);view_tween_policy(s);return s;
}
template<class W> void view_text_ref(W& out,const RuntimeSlotTextReference& r) {
    if (!r.container || !r.owner) invalid("resident Text reference must have a container and local owner");
    out.number(r.container,4);out.number(r.owner,8);out.number(r.page_generation,8);
}
RuntimeSlotTextReference view_text_ref(ValueReader& in) {
    RuntimeSlotTextReference r;r.container=number<std::uint32_t>(in,nullptr);r.owner=in.number(8);r.page_generation=in.number(8);
    if(!r.container || !r.owner)invalid("resident Text reference must have a container and local owner");return r;
}
template<class W> std::size_t view_source(W& out,const BacklogPage& p,RuntimeSlotLimits limits) {
    auto bytes=add(32,p.annotation.size(),limits.history.max_page_bytes);
    text(out,p.annotation,limits.history.max_annotation_bytes,true);fonts(out,p.start_fonts);
    for(const auto& f:p.start_fonts)bytes=add(bytes,64+f.face.size(),limits.history.max_page_bytes);
    bool print=false;for(const auto& t:p.tags){print|=t.name=="print";bytes=add(bytes,32+validate_tag(t),limits.history.max_page_bytes);}
    if(!print)invalid("resident Backlog source has no actual print");tags(out,p.tags,limits.history.max_tags_per_page);
    out.number(bool(p.logical_bounds),1);
    if(p.logical_bounds){bytes=add(bytes,sizeof(FloatRect),limits.history.max_page_bytes);
        for(double v:{p.logical_bounds->x,p.logical_bounds->y,p.logical_bounds->width,p.logical_bounds->height}){
            finite(v);if(v!=static_cast<float>(v))invalid("resident history envelope must retain binary32 values");out.scalar(static_cast<float>(v));}
        if(p.logical_bounds->width<=0 || p.logical_bounds->height<=0)invalid("resident history envelope is not positive");}
    out.number(bool(p.native_fonts),1);if(p.native_fonts){fonts(out,*p.native_fonts);
        for(const auto& f:*p.native_fonts)bytes=add(bytes,64+f.face.size(),limits.history.max_page_bytes);}
    return bytes;
}
std::size_t view_source(ValueReader& in,BacklogPage* out,RuntimeSlotLimits limits) {
    auto annotation=text(in,out?&out->annotation:nullptr,limits.history.max_annotation_bytes,true);
    auto bytes=add(32,annotation.size(),limits.history.max_page_bytes);
    const auto font_count=count(in,FontState::maximum_stack,72);if(out)out->start_fonts.reserve(font_count);
    for(std::size_t i=0;i<font_count;++i){FontStyle f;bytes=add(bytes,64+font(in,out?&f:nullptr),limits.history.max_page_bytes);if(out)out->start_fonts.push_back(std::move(f));}
    const auto tags_count=count(in,limits.history.max_tags_per_page,18);bool print=false;
    if(out)out->tags.reserve(tags_count);
    for(std::size_t i=0;i<tags_count;++i){ScriptTag t;bool isprint=false;bytes=add(bytes,32+tag(in,out?&t:nullptr,&isprint),limits.history.max_page_bytes);print|=isprint;if(out)out->tags.push_back(std::move(t));}
    if(!print)invalid("resident Backlog source has no actual print");
    if(boolean(in)){FloatRect r{scalar(in),scalar(in),scalar(in),scalar(in)};if(r.width<=0 || r.height<=0)invalid("resident history envelope is not positive");
        bytes=add(bytes,sizeof(FloatRect),limits.history.max_page_bytes);if(out)out->logical_bounds=r;}
    if(boolean(in)){const auto n=count(in,FontState::maximum_stack,72);if(out){out->native_fonts.emplace();out->native_fonts->reserve(n);}
        for(std::size_t i=0;i<n;++i){FontStyle f;bytes=add(bytes,64+font(in,out?&f:nullptr),limits.history.max_page_bytes);if(out)out->native_fonts->push_back(std::move(f));}}
    return bytes;
}
template<class W> void view_options(W& out,const BacklogViewOptions& value) {
    if(value.mode!=BacklogViewMode::pages && value.mode!=BacklogViewMode::scroll)invalid("unknown resident Backlog mode");
    if(value.viewport.width<=0 || value.viewport.height<=0 || value.viewport.width>8192 || value.viewport.height>8192 || std::abs(std::int64_t(value.viewport.x))>1000000 || std::abs(std::int64_t(value.viewport.y))>1000000)invalid("resident Backlog viewport is not positive");
    out.number(static_cast<unsigned>(value.mode),1);rect(out,value.viewport);
    for(float f:{value.margin_top,value.margin_middle,value.margin_bottom}){finite(f);out.scalar(f);}
}
BacklogViewOptions view_options(ValueReader& in) {
    BacklogViewOptions o;auto mode=in.number(1);if(mode>1)invalid("unknown resident Backlog mode");o.mode=static_cast<BacklogViewMode>(mode);o.viewport=rect(in);
    if(o.viewport.width<=0 || o.viewport.height<=0 || o.viewport.width>8192 || o.viewport.height>8192 || std::abs(std::int64_t(o.viewport.x))>1000000 || std::abs(std::int64_t(o.viewport.y))>1000000)invalid("resident Backlog viewport is not positive");
    o.margin_top=scalar(in);o.margin_middle=scalar(in);o.margin_bottom=scalar(in);
    return o;
}
template<class W> void view_backlog(W& out,const RuntimeSlotBacklogView& value,RuntimeSlotLimits limits) {
    view_options(out,value.options);view_text_ref(out,value.shadow);view_text_ref(out,value.source);out.number(bool(value.source_root),1);if(value.source_root)out.number(*value.source_root,8);out.number(value.font_baseline,1);
    if(value.font_baseline<1 || value.font_baseline>3)invalid("resident Backlog font baseline lacks its actual typed producer");
    for(const auto& bank:value.directional){count(out,bank.size(),8);for(const auto& spec:bank)view_tween(out,spec);}
    count(out,value.pages.size(),limits.history.max_pages);out.number(value.selected,4);out.number(value.session,8);
    finite(value.top);finite(value.scroll_minimum);out.scalar(value.top);out.scalar(value.scroll_minimum);
    std::size_t total=0;for(const auto& row:value.pages){
        // Reuse the real Store page bound without building history or Text.
        total=add(total,view_source(out,row.source,limits),limits.history.max_total_bytes);
        finite(row.offset);finite(row.height);finite(row.logical_height);if(row.height<0 || row.logical_height<0)invalid("resident Backlog row height is negative");
        out.scalar(row.offset);out.scalar(row.height);out.real(row.logical_height);out.number(row.materialized,1);out.number(bool(row.receiver),1);
        if(row.receiver)view_text_ref(out,*row.receiver);count(out,row.voices.size(),4096);
        for(const auto& v:row.voices){out.number(v.first,4);out.number(v.last,4);tag(out,v.voice);}}
}
void view_backlog(ValueReader& in,RuntimeSlotBacklogView* out,RuntimeSlotLimits limits) {
    auto options=view_options(in);auto shadow=view_text_ref(in);auto source=view_text_ref(in);std::optional<PortableSceneNodeId> source_root;if(boolean(in)){source_root=in.number(8);if(!*source_root)invalid("Backlog source root has a zero identity");}const auto baseline=in.number(1);
    if(baseline<1 || baseline>3)invalid("resident Backlog font baseline lacks its actual typed producer");
    if(out){out->options=options;out->shadow=shadow;out->source=source;out->source_root=source_root;out->font_baseline=static_cast<std::uint8_t>(baseline);}
    for(unsigned b=0;b<4;++b){const auto n=count(in,8,29);if(out)out->directional[b].reserve(n);
        for(std::size_t i=0;i<n;++i){auto spec=view_tween(in);if(out)out->directional[b].push_back(spec);}}
    const auto n=count(in,limits.history.max_pages,31);const auto selected=in.number(4),session=in.number(8);const auto top=scalar(in),minimum=scalar(in);
    if(!n || selected>=n || !session || minimum>0)invalid("resident Backlog active page/selection/session is inconsistent");
    if(out){out->selected=static_cast<std::uint32_t>(selected);out->session=session;out->top=top;out->scroll_minimum=minimum;out->pages.reserve(n);}
    std::size_t total=0;for(std::size_t i=0;i<n;++i){RuntimeSlotBacklogPage row;total=add(total,view_source(in,out?&row.source:nullptr,limits),limits.history.max_total_bytes);
        row.offset=scalar(in);row.height=scalar(in);row.logical_height=real(in);row.materialized=boolean(in);const bool ref=boolean(in);
        if(row.height<0 || row.logical_height<0)invalid("resident Backlog row height is negative");if(ref)row.receiver=view_text_ref(in);
        const auto voices=count(in,4096,26);if(out)row.voices.reserve(voices);
        for(std::size_t v=0;v<voices;++v){BacklogVoiceSpan span;span.first=number<std::uint32_t>(in,nullptr);span.last=number<std::uint32_t>(in,nullptr);
            if(span.first>span.last)invalid("resident Backlog voice Character span is reversed");tag(in,out?&span.voice:nullptr);if(out)row.voices.push_back(std::move(span));}
        if(row.materialized!=ref || (!row.materialized && voices))invalid("resident Backlog row lacks its actual receiver");if(out)out->pages.push_back(std::move(row));}
}
void overlay_policy(const RuntimeSlotOverlayPosition& p) {
    if(p.color_multiply>0xffffff || static_cast<unsigned>(p.surface)>1 || static_cast<unsigned>(p.cache)>1)invalid("owned overlay retains an unsupported source/cache alias");
    (void)compose_layer_transform(p.transform);SceneNode node;node.properties=p.properties;node.style=p.style;node.sampling=p.sampling;node.surface_format=p.surface_format;
    node.intermediate.enabled=p.intermediate_enabled;node.intermediate.raw_format=p.intermediate_format;node.intermediate.local_extent=p.intermediate_extent;node.intermediate.local_rectangle=p.intermediate_rectangle;
    validate_scene_node(node);
}
template<class W> void overlay_position(W& out,const RuntimeSlotOverlayPosition& p) {
    overlay_policy(p);properties(out,p.properties);transform(out,p.transform);
    out.number(static_cast<unsigned>(p.style.mode),1);out.number(p.style.color_key,4);out.number(static_cast<std::uint32_t>(p.style.mask_vague),4);out.number(static_cast<std::uint32_t>(p.style.mask_step),4);out.number(p.style.negative,1);out.number(p.style.grayscale,1);
    out.number(static_cast<unsigned>(p.sampling),1);out.number(p.color_multiply,4);out.number(p.intermediate_enabled,1);out.number(p.intermediate_format,4);out.number(p.surface_format,4);
    out.number(bool(p.intermediate_extent),1);if(p.intermediate_extent)rect(out,*p.intermediate_extent);
    out.number(bool(p.intermediate_rectangle),1);if(p.intermediate_rectangle){const auto& r=*p.intermediate_rectangle;for(double d:{r.x,r.y,r.width,r.height}){finite(d);out.real(d);}}
    out.number(static_cast<unsigned>(p.surface),1);out.number(static_cast<unsigned>(p.cache),1);
}
void overlay_position(ValueReader& in,RuntimeSlotOverlayPosition* out) {
    RuntimeSlotOverlayPosition p;auto& v=p.properties;
    v.transform={real(in),real(in),real(in),real(in),real(in),real(in)};v.tint={real(in),real(in),real(in),real(in)};v.opacity=real(in);v.visible=boolean(in);v.z=integer(in);
    if(boolean(in))v.clip=rect(in);auto sibling=text(in,nullptr,256);ascii_name(sibling,256,true);v.sibling_name.assign(sibling);v.sibling_kind=sibling.empty()?SiblingKeyKind::numeric:SiblingKeyKind::identifier;v.transform_active=boolean(in);
    validate_affine(v.transform);validate_color(v.tint);if(v.clip && (v.clip->width<0 || v.clip->height<0))invalid("owned overlay clip is negative");
    p.transform=transform(in);p.style.mode=static_cast<LayerBlendMode>(in.number(1));p.style.color_key=number<std::uint32_t>(in,nullptr);
    p.style.mask_vague=integer(in);p.style.mask_step=integer(in);p.style.negative=boolean(in);p.style.grayscale=boolean(in);p.sampling=static_cast<Sampling>(in.number(1));p.color_multiply=number<std::uint32_t>(in,nullptr);
    p.intermediate_enabled=boolean(in);p.intermediate_format=number<std::uint32_t>(in,nullptr);p.surface_format=number<std::uint32_t>(in,nullptr);if(boolean(in))p.intermediate_extent=rect(in);
    if(boolean(in))p.intermediate_rectangle=FloatRect{real(in),real(in),real(in),real(in)};p.surface=static_cast<LayerSurfaceAvailability>(in.number(1));p.cache=static_cast<LayerSurfaceAvailability>(in.number(1));overlay_policy(p);if(out)*out=std::move(p);
}

RuntimeSlotOverlayPosition resident_overlay_property(const RuntimeSlotState& state,RuntimeSlotPropertyId id) {
    const auto& property=resident_property_reference(state,id);
    if(!property.detached || !property.live.empty())invalid("rootless Backlog requires its true owned position cell");
    const auto& value=*property.detached;const auto& node=value.scene.nodes.front();
    if(node.kind!=SceneNodeKind::group || node.bounds.x || node.bounds.y || node.bounds.width || node.bounds.height
        || node.image || node.source || node.requested_source || node.source_rectangle || node.requested_source_rectangle
        || node.shader || node.ordinary_mask || node.intermediate.mask || node.logical_envelope
        || value.surface_image || value.cache_image)invalid("rootless Backlog position is not its plain actual producer");
    const auto& event=resident_event_reference(state,property.event);
    if(event.previous_hit || event.value.draggable || event.drag_start.x!=-1 || event.drag_start.y!=-1
        || event.layer_start.x || event.layer_start.y || !event.live.empty())invalid("owned Backlog event is not pristine");
    for(unsigned i=0;i<6;++i)if(event.value.callbacks[i] || !event.value.enabled[i])invalid("owned Backlog event has a foreign callback/mode");
    RuntimeSlotOverlayPosition result;result.properties=node.properties;result.transform=value.transform;result.style=node.style;result.sampling=node.sampling;
    result.color_multiply=value.color_multiply;result.intermediate_enabled=node.intermediate.enabled;result.intermediate_format=node.intermediate.raw_format;
    result.intermediate_extent=node.intermediate.local_extent;result.intermediate_rectangle=node.intermediate.local_rectangle;result.surface_format=node.surface_format;
    result.surface=value.surface;result.cache=value.cache;overlay_policy(result);return result;
}
template<class W> void resident_descriptor(W& out,const RuntimeSlotResidentView& r,RuntimeSlotLimits limits,std::uint32_t version) {
    const auto& s=r.script;if(s.id!=1 || s.kind>ScriptResidentKind::backlog || (s.previous_status!=0 && s.previous_status!=1 && s.previous_status!=3 && s.previous_status!=4))
        invalid("resident activity identity/kind/prior status is invalid");
    out.number(s.id,4);out.number(static_cast<unsigned>(s.kind),1);out.number(static_cast<std::uint32_t>(s.previous_status),4);
    out.number(bool(s.entry_clock),1);if(s.entry_clock)out.number(*s.entry_clock,4);out.number(s.previous_touch_hold,1);
    view_text_ref(out,r.receiver);out.number(r.root,8);
    if(version>=3) {
        if(r.overlay_position || (s.kind==ScriptResidentKind::backlog && bool(r.root)==bool(r.position))
            || (s.kind==ScriptResidentKind::hide && r.position))invalid("Views3 resident position lacks its exact actual role");
        out.number(r.position,4);
    } else {
        if(r.position || (s.kind==ScriptResidentKind::backlog && bool(r.root)==bool(r.overlay_position))
            || (s.kind==ScriptResidentKind::hide && r.overlay_position))invalid("legacy resident position lacks its exact actual role");
        out.number(bool(r.overlay_position),1);if(r.overlay_position)overlay_position(out,*r.overlay_position);
    }
    if((s.kind==ScriptResidentKind::backlog)!=bool(r.backlog))invalid("resident activity type differs from actual view value");
    if(r.backlog)view_backlog(out,*r.backlog,limits);
}
void resident_descriptor(ValueReader& in,RuntimeSlotResidentView* out,RuntimeSlotLimits limits,std::uint32_t version) {
    RuntimeSlotResidentView r;r.script.id=number<std::uint32_t>(in,nullptr);r.script.kind=static_cast<ScriptResidentKind>(in.number(1));r.script.previous_status=integer(in);
    if(r.script.id!=1 || r.script.kind>ScriptResidentKind::backlog || (r.script.previous_status!=0 && r.script.previous_status!=1 && r.script.previous_status!=3 && r.script.previous_status!=4))
        invalid("resident activity identity/kind/prior status is invalid");
    if(boolean(in))r.script.entry_clock=number<std::uint32_t>(in,nullptr);r.script.previous_touch_hold=boolean(in);r.receiver=view_text_ref(in);r.root=in.number(8);
    if(version>=3) {
        r.position=number<std::uint32_t>(in,nullptr);
        if((r.script.kind==ScriptResidentKind::backlog && bool(r.root)==bool(r.position))
            || (r.script.kind==ScriptResidentKind::hide && r.position))invalid("Views3 resident position lacks its exact actual role");
    } else {
        const bool overlay=boolean(in);
        if(overlay){if(out)r.overlay_position.emplace();overlay_position(in,out?&*r.overlay_position:nullptr);}
        if((r.script.kind==ScriptResidentKind::backlog && bool(r.root)==overlay)
            || (r.script.kind==ScriptResidentKind::hide && overlay))invalid("legacy resident position lacks its exact actual role");
    }
    if(r.script.kind==ScriptResidentKind::backlog){if(out)r.backlog.emplace();view_backlog(in,out?&*r.backlog:nullptr,limits);}
    if(out)*out=std::move(r);
}
template<class W> void outgoing_backlog_values(W& out,const std::vector<RuntimeSlotBacklogOutgoing>& values) {
    count(out,values.size(),maximum_backlog_outgoing_leases);
    for(const auto& value:values) {
        view_text_ref(out,value.receiver);out.number(bool(value.root),1);
        if(value.root){if(!*value.root)invalid("outgoing Backlog root is zero");out.number(*value.root,8);}
        if(!value.position)invalid("outgoing Backlog lacks its actual position cell");out.number(value.position,4);
    }
}
void outgoing_backlog_values(ValueReader& in,std::vector<RuntimeSlotBacklogOutgoing>* out) {
    const auto n=count(in,maximum_backlog_outgoing_leases,25);if(out)out->reserve(n);
    for(std::size_t i=0;i<n;++i) {
        RuntimeSlotBacklogOutgoing value;value.receiver=view_text_ref(in);
        if(boolean(in)){value.root=in.number(8);if(!*value.root)invalid("outgoing Backlog root is zero");}
        value.position=number<std::uint32_t>(in,nullptr);
        if(!value.position)invalid("outgoing Backlog lacks its actual position cell");
        if(out)out->push_back(std::move(value));
    }
}
template<class W> void attached_backlog_values(W& out,const std::vector<RuntimeSlotAttachedBacklog>& values,RuntimeSlotLimits limits) {
    count(out,values.size(),limits.scene.max_nodes);PortableSceneNodeId previous=0;
    for(const auto& value:values) {
        if(!value.root || value.root<=previous)invalid("attached Backlog roots are not canonical");
        previous=value.root;out.number(value.root,8);view_text_ref(out,value.receiver);view_backlog(out,value.view,limits);
    }
}
void attached_backlog_values(ValueReader& in,std::vector<RuntimeSlotAttachedBacklog>* out,RuntimeSlotLimits limits) {
    const auto n=count(in,limits.scene.max_nodes,28);if(out)out->reserve(n);PortableSceneNodeId previous=0;
    for(std::size_t i=0;i<n;++i) {
        RuntimeSlotAttachedBacklog value;value.root=in.number(8);
        if(!value.root || value.root<=previous)invalid("attached Backlog roots are not canonical");
        previous=value.root;value.receiver=view_text_ref(in);view_backlog(in,out?&value.view:nullptr,limits);
        if(out)out->push_back(std::move(value));
    }
}
using ViewTextBytes = std::vector<std::pair<std::uint32_t,std::string>>;
template<class W> void resident_views(W& out,const RuntimeSlotViews& value,const ViewTextBytes& text_bytes,RuntimeSlotLimits limits) {
    if(!value.version || value.version>4)invalid("unsupported resident Views version");out.number(value.version,4);
    if(value.version<3 && (!value.event_cells.empty() || !value.properties.empty() || !value.temporary_drag.empty()
        || !value.outgoing_backlog.empty() || !value.attached_backlogs.empty() || (value.resident && value.resident->position)))
        invalid("legacy Views cannot retain Views3 property/event/drag/attached owners");
    if(value.version==1){if(value.resident || !value.containers.empty() || !value.history_font_origins.empty() || std::any_of(value.directional.begin(),value.directional.end(),[](const auto& bank){return !bank.empty();}))invalid("legacy empty Views writer cannot encode resident state");out.number(0,4);return;}
    count(out,value.containers.size(),view_text_container_limit(value.version));std::uint32_t previous=1;
    for(std::size_t i=0;i<value.containers.size();++i){const auto& c=value.containers[i];if(c.id!=previous+1 || (c.text.version<5 || c.text.version>PortableTextState::current_version))invalid("resident Text container IDs/version are not canonical");previous=c.id;
        out.number(c.id,4);out.text(text_bytes.empty()?std::string_view{}:std::string_view(text_bytes.at(i).second));}
    for(const auto& bank:value.directional){count(out,bank.size(),8);for(const auto& spec:bank)view_tween(out,spec);}
    out.number(bool(value.resident),1);if(value.resident)resident_descriptor(out,*value.resident,limits,value.version);
    count(out,value.history_font_origins.size(),FontState::maximum_messages);for(const auto& r:value.history_font_origins)view_text_ref(out,r);
    if(value.version>=3)resident_property_cells(out,value,limits);
    if(value.version>=3)outgoing_backlog_values(out,value.outgoing_backlog);
    if(value.version>=3)attached_backlog_values(out,value.attached_backlogs,limits);
    if(value.version>=4)ordinary_graph(out,value.ordinary);
}
void resident_views(ValueReader& in,RuntimeSlotViews* out,const PortableImages& images,RuntimeSlotLimits limits) {
    const auto version=in.number(4);if(!version || version>4)invalid("unsupported resident Views version");if(out)out->version=static_cast<std::uint32_t>(version);
    if(version==1){if(in.number(4))invalid("legacy Views1 is not empty");return;}
    const auto n=count(in,view_text_container_limit(static_cast<std::uint32_t>(version)),8);if(out)out->containers.reserve(n);std::uint32_t previous=1;
    std::array<std::pair<std::uint32_t,std::string_view>,maximum_extended_view_text_containers> borrowed{};
    for(std::size_t i=0;i<n;++i){const auto id=number<std::uint32_t>(in,nullptr);if(id!=previous+1)invalid("resident Text container IDs are not canonical");previous=id;borrowed[i]={id,in.text(std::min(view_limit(limits),limits.text.wire_bytes))};}
    for(unsigned b=0;b<4;++b){const auto n=count(in,8,29);if(out)out->directional[b].reserve(n);for(std::size_t i=0;i<n;++i){auto spec=view_tween(in);if(out)out->directional[b].push_back(spec);}}
    if(boolean(in)){RuntimeSlotResidentView resident;resident_descriptor(in,out?&resident:nullptr,limits,static_cast<std::uint32_t>(version));if(out)out->resident=std::move(resident);}
    const auto origins=count(in,FontState::maximum_messages,20);if(out)out->history_font_origins.reserve(origins);std::uint64_t old_owner=0;
    for(std::size_t i=0;i<origins;++i){auto r=view_text_ref(in);if(r.container!=1 || r.owner<=old_owner)invalid("actual primary history font origins are not canonical");old_owner=r.owner;if(out)out->history_font_origins.push_back(r);}
    if(version>=3)resident_property_cells(in,out,images,limits);
    if(version>=3)outgoing_backlog_values(in,out?&out->outgoing_backlog:nullptr);
    if(version>=3)attached_backlog_values(in,out?&out->attached_backlogs:nullptr,limits);
    if(version>=4)ordinary_graph(in,out?&out->ordinary:nullptr);
    // Whole structural borrowed preflight is completed by decoded<T> before
    // this owning pass. Each Text codec independently performs its full borrowed
    // preflight against the one common image catalog before copying its DTO.
    if(out)for(std::size_t i=0;i<n;++i){auto policy=text_limits(limits);policy.wire_bytes=std::min(policy.wire_bytes,view_limit(limits));
        auto text=decode_portable_text_state(borrowed[i].second,images,policy);if(text.version<5 || text.version>PortableTextState::current_version)invalid("resident rows require actual retained Text");out->containers.push_back({borrowed[i].first,std::move(text)});}
}
ViewTextBytes resident_text_bytes(const RuntimeSlotState& state,RuntimeSlotLimits limits) {
    ValueSize metadata(view_limit(limits));resident_views(metadata,state.views,{},limits);
    std::size_t bytes=metadata.size();ViewTextBytes result;result.reserve(state.views.containers.size());
    for(const auto& c:state.views.containers){auto policy=text_limits(limits);policy.wire_bytes=std::min(policy.wire_bytes,view_limit(limits)-bytes);
        auto wire=encode_portable_text_state(c.text,state.images,policy);bytes=add(bytes,wire.size(),view_limit(limits));result.emplace_back(c.id,std::move(wire));}return result;
}
const PortableTextState& resident_text(const RuntimeSlotState& state,std::uint32_t id) {
    if(id==1)return state.text;if(id<2 || id-2>=state.views.containers.size() || state.views.containers[id-2].id!=id)invalid("resident references an absent Text container");return state.views.containers[id-2].text;
}
const PortableTextMessage& resident_receiver(const RuntimeSlotState& state,const RuntimeSlotTextReference& r) {
    const auto& text=resident_text(state,r.container);for(const auto& m:text.text.messages)if(m.owner==r.owner){if(m.generation!=r.page_generation)invalid("resident Text CURRENT epoch differs from its actual receiver");return m;}
    invalid("resident references an absent container-local Text owner");
}
void resident_voice_link_policy(const RuntimeSlotState& state, const RuntimeSlotBacklogPage& page) {
    if (page.voices.empty() || !page.receiver) return;
    const auto& text = resident_text(state,page.receiver->container);
    const auto group = text.links.find(page.receiver->owner);
    if (text.version < 6 || group == text.links.end()) invalid("Backlog voice has no actual saved Text Link group");
    for (const auto& voice : page.voices) {
        std::size_t matches = 0;
        for (const auto& link : group->second) {
            if (!link.square || link.characters.size() != voice.last - voice.first) continue;
            bool same = true;
            for (std::size_t i = 0; i < link.characters.size(); ++i)
                if (link.characters[i] != voice.first + i) { same = false; break; }
            matches += same;
        }
        if (matches != 1) invalid("Backlog voice interval lacks one exact actual Text Link producer");
    }
}
bool same_view_tag(const ScriptTag& a,const ScriptTag& b) {
    return a.name==b.name && a.parameters==b.parameters && a.source==b.source && a.line==b.line
        && a.loader_lua_complete==b.loader_lua_complete && a.event_handler_command==b.event_handler_command && a.string_charset==b.string_charset;
}
template<class Resolve> void backlog_value_policy(const RuntimeSlotState& state,const RuntimeSlotBacklogView& b,
    const RuntimeSlotTextReference& receiver,double position_top,bool current_banks,Resolve&& resolve,RuntimeSlotLimits limits) {
    const auto& views=state.views;
    const auto same_spec=[](const TextAlphaTween& a,const TextAlphaTween& b){return a.delta==b.delta && a.duration==b.duration && a.glyph_delay==b.glyph_delay && a.direction==b.direction && a.observed_float_alpha==b.observed_float_alpha && a.property==b.property && a.ease==b.ease && a.yoyo==b.yoyo && a.entire_block==b.entire_block && a.random_delay==b.random_delay;};
            const auto& source=resolve(b.source);if(b.source.container!=1 || !source.name)invalid("Backlog source lease is not its actual named primary receiver");
            if(b.source_root && (!state.extras.message_roots.count(*b.source_root) || state.extras.message_roots.at(*b.source_root)!=b.source.owner || std::none_of(state.scenes[0].nodes.begin(),state.scenes[0].nodes.end(),[&](const auto& n){return n.id==*b.source_root;})))invalid("Backlog source root differs from its real entry primary receiver");
            const auto& shadow=resolve(b.shadow);if(b.shadow.container==1 || !shadow.name)invalid("Backlog shadow is not its distinct true cloned container");
            if(b.pages.empty() || b.pages.size()>limits.history.max_pages || b.selected>=b.pages.size() || !b.session || b.font_baseline<1 || b.font_baseline>3)
                invalid("Backlog lacks its actual active View entry/selection/template");
            finite(b.top);finite(b.scroll_minimum);if(b.scroll_minimum>0 || b.top!=position_top)invalid("Backlog Top differs from its actual bound cell");
            if(current_banks)for(unsigned i=0;i<4;++i)if(b.directional[i].size()!=views.directional[i].size() || !std::equal(b.directional[i].begin(),b.directional[i].end(),views.directional[i].begin(),same_spec))invalid("active Backlog template differs from its actual independent bank owner");
            float cursor=b.options.margin_top;
            for(std::size_t i=0;i<b.pages.size();++i){const auto& p=b.pages[i];finite(p.offset);finite(p.height);finite(p.logical_height);
                if(p.height<0 || p.logical_height<0 || p.materialized!=bool(p.receiver))invalid("Backlog page has invalid actual materialization/height");
                if(p.source.logical_bounds && p.height!=static_cast<float>(p.source.logical_bounds->height))invalid("Backlog page captured height differs from entry history");
                if(p.offset!=cursor-(p.source.logical_bounds?static_cast<float>(p.source.logical_bounds->y):0))invalid("Backlog row placement differs from its actual entry pages");
                cursor+=p.height;if(i+1<b.pages.size())cursor+=b.options.margin_middle;finite(cursor);
                if(!p.materialized){if(!p.source.logical_bounds || p.logical_height || !p.voices.empty())invalid("Backlog lazy row lacks actual logical metadata");continue;}
                const auto& m=resolve(*p.receiver);std::uint32_t chars=0;for(const auto& block:m.blocks){if(block.glyphs.size()>UINT32_MAX-chars)invalid("Backlog current Character count overflow");chars+=static_cast<std::uint32_t>(block.glyphs.size());}
                const bool empty=!chars && m.actual_blocks.empty();if(!empty && !m.prepared)invalid("Backlog nonempty CURRENT lacks actual Ready state");
                if(empty && !p.voices.empty())invalid("OUT-only row cannot produce CURRENT voice hits");bound(p.voices.size(),4096);
                for(const auto& span:p.voices){if(span.first>span.last || span.last>chars || std::none_of(p.source.tags.begin(),p.source.tags.end(),[&](const auto& t){return same_view_tag(t,span.voice);}))invalid("Backlog voice lacks its actual CURRENT Character/source references");}
                resident_voice_link_policy(state,p);
            }
            cursor+=b.options.margin_bottom;finite(cursor);if(b.scroll_minimum!=std::min(0.0f,static_cast<float>(b.options.viewport.height)-cursor))invalid("Backlog scroll minimum differs from actual placement");
            if(b.options.mode==BacklogViewMode::pages){
            if(!b.pages[b.selected].materialized || !b.pages[b.selected].receiver)invalid("Backlog selected row has not been materialized");
            const auto& selected=*b.pages[b.selected].receiver;if(selected.container!=receiver.container || selected.owner!=receiver.owner || selected.page_generation!=receiver.page_generation)
                invalid("Backlog resident receiver differs from the actual selected row");
            }else for(const auto& row:b.pages){const float upper=row.offset+b.top;
                if(upper<=b.options.viewport.height && upper+row.height>=0 && !row.materialized)invalid("visible Backlog scroll row lacks its actual Ready receiver");}

}
void resident_views_policy(const RuntimeSlotState& state,RuntimeSlotLimits limits) {
    const auto& views=state.views;if(!views.version || views.version>4)invalid("unsupported resident Views version");
    if(views.version==1 && (views.resident || !views.containers.empty() || !views.history_font_origins.empty() || std::any_of(views.directional.begin(),views.directional.end(),[](const auto& bank){return !bank.empty();})))invalid("legacy Views1 cannot carry actual resident state");
    resident_property_cells_policy(state,limits);
    ordinary_graph_policy(state,limits);
    bound(views.containers.size(),view_text_container_limit(views.version));bound(views.history_font_origins.size(),FontState::maximum_messages);
    if((views.resident || !views.history_font_origins.empty() || !views.containers.empty()) && (state.text.version<5 || state.text.version>PortableTextState::current_version))invalid("Views2 actual state requires primary retained Text");
    std::set<std::uint32_t> reached;std::uint32_t previous=1;const auto text_policy=text_limits(limits);
    for(const auto& c:views.containers){if(c.id!=++previous || (c.text.version<5 || c.text.version>PortableTextState::current_version))invalid("resident Text container identity/version is not canonical");
        portable_text_payload_bytes(c.text,state.images,text_policy.state,text_policy.images);
        if(c.text.text.clock && *c.text.text.clock!=state.header.logical_time_us/1000)invalid("resident Text manager differs from the common logical clock");}
    for(const auto& bank:views.directional){bound(bank.size(),8);for(const auto& spec:bank)view_tween_policy(spec);}
    const auto resolve=[&](const RuntimeSlotTextReference& r)->const PortableTextMessage&{reached.insert(r.container);return resident_receiver(state,r);};
    std::uint64_t old_owner=0;for(const auto& r:views.history_font_origins){if(r.container!=1 || r.owner<=old_owner || !resolve(r).name)invalid("history font origin lacks its actual named primary CURRENT receiver");old_owner=r.owner;}
    if(views.resident){const auto& r=*views.resident;const auto& value=r.script;
        if(value.id!=1 || value.kind>ScriptResidentKind::backlog || (value.previous_status!=0 && value.previous_status!=1 && value.previous_status!=3 && value.previous_status!=4)
            || (value.entry_clock && *value.entry_clock>state.header.logical_time_us/1000))invalid("resident actual entry values are invalid");
        const auto& receiver=resolve(r.receiver);if(value.kind==ScriptResidentKind::hide && !receiver.name)invalid("Hide effect receiver is not its actual named Text owner");
        const bool in_current=std::any_of(state.scenes[0].nodes.begin(),state.scenes[0].nodes.end(),[&](const auto& n){return n.id==r.root;});
        const unsigned bank=value.kind==ScriptResidentKind::backlog && !in_current?1u:0u;
        const auto node=std::find_if(state.scenes[bank].nodes.begin(),state.scenes[bank].nodes.end(),[&](const auto& n){return n.id==r.root;});
        const auto cell=state.extras.interactions[bank].find(r.root);
        if(views.version>=3) {
            if(r.overlay_position || (value.kind==ScriptResidentKind::backlog && bool(r.root)==bool(r.position))
                || (value.kind==ScriptResidentKind::hide && r.position))invalid("Views3 resident position has no exact actual role");
        } else if(r.position || (value.kind==ScriptResidentKind::backlog && bool(r.root)==bool(r.overlay_position))
            || (value.kind==ScriptResidentKind::hide && r.overlay_position))invalid("legacy resident position has no exact actual role");
        if(r.root && (node==state.scenes[bank].nodes.end() || cell==state.extras.interactions[bank].end() || state.extras.forked_layer_states.count(r.root)))
            invalid("resident property root is absent, forked or cannot supply the same current-only cell");
        if(r.overlay_position)overlay_policy(*r.overlay_position);
        if(value.kind==ScriptResidentKind::hide){
            if(r.backlog || !state.extras.project_message_hide || r.receiver.container!=1 || !receiver.name || state.text.text.selected!=*receiver.name)
                invalid("Hide has no actual selected primary effect receiver producer");
            if(r.root ? (!state.extras.message_roots.count(r.root) || state.extras.message_roots.at(r.root)!=r.receiver.owner)
                      : state.text.layered.at(*receiver.name))
                invalid("Hide actual rooted/unlayered presentation does not match its effect receiver");
        }
        else {if(!r.backlog || (r.root ? (!state.extras.history.bound_root || *state.extras.history.bound_root!=r.root) : bool(state.extras.history.bound_root)))invalid("Backlog position role differs from its actual rooted/owned-overlay producer");
            const double top=r.position?resident_overlay_property(state,r.position).transform.position.y
                :(r.overlay_position?r.overlay_position->transform.position.y:cell->second.transform.position.y);
            backlog_value_policy(state,*r.backlog,r.receiver,top,true,resolve,limits);
        }
    }
    if(views.version<3 && !views.outgoing_backlog.empty())invalid("legacy Views cannot archive outgoing Backlog leases");
    bound(views.outgoing_backlog.size(),maximum_backlog_outgoing_leases);
    std::set<std::pair<std::uint32_t,PortableTextOwnerId>> outgoing_receivers;
    for(const auto& outgoing:views.outgoing_backlog) {
        const auto& ref=outgoing.receiver;const auto& message=resolve(ref);
        if(ref.container==1 || !message.name || !message.blocks.empty() || !message.actual_blocks.empty()
            || !message.tweens.empty() || !outgoing_receivers.emplace(ref.container,ref.owner).second)
            invalid("outgoing Backlog lacks its unique cleared private Text receiver");
        if(views.resident && views.resident->receiver.container==ref.container
            && views.resident->receiver.owner==ref.owner)
            invalid("outgoing Backlog cannot reuse an active resident mutation receiver");
        const auto& position=resident_property_reference(state,outgoing.position);
        if(outgoing.root && std::none_of(position.live.begin(),position.live.end(),[&](const auto& at){return at.node==*outgoing.root;}))
            invalid("outgoing Backlog root differs from its actual retained property cell");
        if(outgoing.root && (!*outgoing.root || std::none_of(state.scenes.begin(),state.scenes.end(),[&](const auto& scene){
            return std::any_of(scene.nodes.begin(),scene.nodes.end(),[&](const auto& node){return node.id==*outgoing.root;});})))
            invalid("outgoing Backlog root is absent from both Scene banks");
    }
    if(views.version<3 && !views.attached_backlogs.empty())invalid("attached Backlog requires Views3");
    bound(views.attached_backlogs.size(),limits.scene.max_nodes);
    PortableSceneNodeId previous_root=0;bool bound_found=!state.extras.history.bound_root;
    for(const auto& attached:views.attached_backlogs){
        if(!attached.root || attached.root<=previous_root || attached.view.options.mode!=BacklogViewMode::scroll)
            invalid("attached Backlog root order or actual mode is invalid");
        previous_root=attached.root;
        const auto has_node=[&](unsigned bank){return std::any_of(state.scenes[bank].nodes.begin(),state.scenes[bank].nodes.end(),[&](const auto& n){return n.id==attached.root && n.logical_envelope && n.logical_envelope->kind==SceneLogicalEnvelopeKind::ui_content;});};
        const unsigned bank=has_node(0)?0:1;const auto cell=state.extras.interactions[bank].find(attached.root);
        if(!has_node(bank) || cell==state.extras.interactions[bank].end() || state.extras.forked_layer_states.count(attached.root)
            || (views.resident && views.resident->root==attached.root))
            invalid("attached Backlog lacks its distinct installed current-only root");
        (void)resolve(attached.receiver);
        backlog_value_policy(state,attached.view,attached.receiver,cell->second.transform.position.y,false,resolve,limits);
        bound_found|=state.extras.history.bound_root==attached.root;
    }
    if(views.resident && views.resident->backlog && state.extras.history.bound_root==views.resident->root)bound_found=true;
    if(views.version>=3 && !bound_found)invalid("selected Backlog root has no actual attached view owner");
    for(const auto& c:views.containers)if(!reached.count(c.id))invalid("resident Text container is orphaned");
    ValueSize metadata(view_limit(limits));resident_views(metadata,views,{},limits);
}
