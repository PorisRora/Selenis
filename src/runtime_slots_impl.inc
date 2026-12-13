// SPDX-License-Identifier: GPL-3.0-or-later
// Included inside Runtime::Impl: domain codecs remain in runtime_slot_state.
    struct SlotPreparationCredit {
        std::size_t maximum, charged = 0;
        void charge(std::size_t bytes) {
            if (bytes > maximum - charged)
                throw std::length_error("joint slot live/archive/candidate preparation peak exceeded");
            charged += bytes;
        }
        std::size_t available(std::size_t reserved = 0) const {
            if (reserved > charged) throw std::logic_error("invalid slot preparation reservation");
            return maximum - (charged - reserved);
        }
    };
    // Restore-only uncached view. Original readonly mounts and the explicit
    // writable resource overlay retain their ordering, without making every
    // decoded source a new persistent ResourceFileService cache entry.
    class SlotResourceView final : public Resources {
        std::shared_ptr<const Resources> readonly_;
        std::shared_ptr<IsolatedFileStore> overlay_;
        std::size_t maximum_;
    public:
        SlotResourceView(std::shared_ptr<const Resources> source,
                         std::shared_ptr<IsolatedFileStore> overlay, std::size_t maximum)
            : readonly_(std::move(source)), overlay_(std::move(overlay)), maximum_(maximum) {
            if (!maximum_) throw std::length_error("slot resource source lacks preparation capacity");
        }
        std::unique_ptr<ResourceStream> open(std::string_view path, ResourceStreamLimits limits = {}) const override {
            const auto key = resource_key(path);
            limits.max_file_bytes = std::min(limits.max_file_bytes, maximum_);
            limits.max_buffer_bytes = std::min(limits.max_buffer_bytes, maximum_);
            if (overlay_) {
                auto bytes = overlay_->read_bounded(key, std::min(limits.max_file_bytes, limits.max_buffer_bytes));
                if (bytes) {
                    const auto length = bytes->size();
                    return std::make_unique<detail::MemoryResourceStream>(
                        std::make_shared<const std::string>(std::move(*bytes)), 0, length, limits);
                }
            }
            return readonly_->open(key, limits);
        }
        std::optional<std::string> read(std::string_view path) const override {
            auto stream = open(path);
            if (!stream) return {};
            std::string bytes(static_cast<std::size_t>(stream->size()), '\0');
            if (bytes.capacity() > maximum_) throw std::length_error("slot resource input capacity exceeded");
            for (std::size_t offset = 0; offset != bytes.size();) {
                const auto count = std::min(bytes.size()-offset,stream->max_read_bytes());
                if (stream->read_at(offset,bytes.data()+offset,count)!=count)
                    throw std::runtime_error("slot resource input ended before its owned extent");
                offset += count;
            }
            return bytes;
        }
        bool contains(std::string_view path) const override {
            const auto key=resource_key(path);
            return (overlay_ && overlay_->contains(key)) || readonly_->contains(key);
        }
    };
    static void charge_slot_surface(SlotPreparationCredit& credit, const SurfaceCache& cache) {
        const auto snapshot=cache.diagnostics();
        const auto& state=snapshot.stats;
        credit.charge(state.cached_pixel_bytes);credit.charge(state.reserved_pixel_bytes);
        credit.charge(state.encoded_bytes);credit.charge(state.ordinary_mask_metadata_bytes);
        // Source identities and prepared edit descriptors use their own Surface
        // metadata limit; both still belong to the joint preparation peak.
        credit.charge(state.source_metadata_bytes);
        credit.charge(state.reserved_source_metadata_bytes);
        // A queued/decoding worker can acquire its declared pixel reservation
        // after this mutex snapshot. Reserve that remaining credit now without
        // cancelling or changing the old owner's still-live queue.
        if(state.queued_jobs) {
            SlotPreparationCredit pixels{snapshot.limits.max_pixel_bytes};
            pixels.charge(state.cached_pixel_bytes);pixels.charge(state.reserved_pixel_bytes);
            pixels.charge(state.ordinary_mask_metadata_bytes);
            // Each queued job reserves at most one image allocation when it
            // starts, so the charge does not depend on an unbounded embedding
            // ceiling. A decoding job's reservation is already in reserved_pixel_bytes.
            const auto jobs=state.queued_jobs;
            const auto per_job=snapshot.limits.image.max_rgba_bytes;
            const auto worst=per_job && jobs>pixels.available()/per_job ? pixels.available() : jobs*per_job;
            credit.charge(worst);
        }
    }
    std::size_t slot_live_preparation_bytes() const {
        SlotPreparationCredit credit{slot_options->preparation_bytes};
        credit.charge(slot_retained_bytes());
        for(const auto& old:runtime_owner->retired_slot_owners_)credit.charge(old->slot_retained_bytes());
        for(const auto& cache:runtime_owner->retired_slot_surfaces_)charge_slot_surface(credit,*cache);
        return credit.charged;
    }
    static void charge_decoded_event_storage(SlotPreparationCredit& credit, const RuntimeSlotExtras& state) {
        // The archive DTO coexists with both live owners. Its map nodes and
        // vector/string capacities are independent from the wire buffer and
        // from the queues reconstructed into the isolated candidate.
        if(state.actual_group_memberships.size()>credit.available()/sizeof(decltype(state.actual_group_memberships)::value_type))
            throw std::length_error("decoded actual Group recipe exceeds preparation credit");
        credit.charge(state.actual_group_memberships.size()*sizeof(decltype(state.actual_group_memberships)::value_type));
        credit.charge(state.events.pending.capacity()*sizeof(EventRecord));
        for (const auto& event : state.events.pending)
            credit.charge(event_payload_storage_bytes(event.name,event.parameters));
        for (const auto* values : {&state.deferred_events.pending,&state.deferred_events.suspended}) {
            credit.charge(values->capacity()*sizeof(ScriptTag));
            for (const auto& value : *values) {
                credit.charge(event_payload_storage_bytes(value.name,value.parameters));
                credit.charge(value.source.capacity());
            }
        }
    }
    static void charge_decoded_view_cell_storage(SlotPreparationCredit& credit,const RuntimeSlotViews& value) {
        const auto capacity=[&](std::size_t count,std::size_t width){if(count && width>credit.available()/count)throw std::length_error("decoded resident cell metadata exceeds joint credit");credit.charge(count*width);};
        capacity(value.event_cells.capacity(),sizeof(RuntimeSlotEventCell));capacity(value.properties.capacity(),sizeof(RuntimeSlotPropertyCell));capacity(value.temporary_drag.capacity(),sizeof(RuntimeSlotTemporaryDragCell));
        for(const auto& cell:value.event_cells){capacity(cell.live.capacity(),sizeof(RuntimeSlotPropertyLocator));for(const auto& callback:cell.value.callbacks)if(callback)credit.charge(runtime_slot_backlog_tag_bytes(callback->tag));}
        for(const auto& cell:value.properties){capacity(cell.live.capacity(),sizeof(RuntimeSlotPropertyLocator));if(cell.detached){const auto& scene=cell.detached->scene;
            capacity(scene.nodes.capacity(),sizeof(PortableSceneNode));capacity(scene.masks.capacity(),sizeof(PortableSceneMask));
            for(const auto& node:scene.nodes){credit.charge(node.properties.sibling_name.capacity());if(node.logical_envelope)capacity(node.logical_envelope->objects.capacity(),sizeof(SceneLogicalEnvelopeObject));}
            for(const auto& mask:scene.masks){credit.charge(mask.requested_resource.capacity());credit.charge(mask.resolved_resource.capacity());credit.charge(mask.values.capacity());}}}
        for(const auto& latch:value.temporary_drag)capacity(latch.bindings.capacity(),sizeof(RuntimeSlotTemporaryDragBinding));
        capacity(value.outgoing_backlog.capacity(),sizeof(RuntimeSlotBacklogOutgoing));
        capacity(value.attached_backlogs.capacity(),sizeof(RuntimeSlotAttachedBacklog));
        const auto& graph=value.ordinary;
        capacity(graph.owners.capacity(),sizeof(RuntimeSlotOrdinaryOwner));capacity(graph.sources.capacity(),sizeof(RuntimeSlotSourceOwner));
        capacity(graph.intermediate_receivers.capacity(),sizeof(RuntimeSlotIntermediateReceiver));
        capacity(graph.placements.size()+graph.tween_targets.size(),sizeof(std::pair<const PortableSceneNodeId,std::uint32_t>)+4*sizeof(void*));
        capacity(graph.backlinks.size(),sizeof(std::pair<const RuntimeSlotPropertyId,std::uint32_t>)+4*sizeof(void*));
        capacity(graph.property_sources.size(),sizeof(decltype(graph.property_sources)::value_type)+4*sizeof(void*));
        for(const auto& bank:graph.scene_sources)capacity(bank.size(),sizeof(std::pair<const PortableSceneNodeId,RuntimeSlotSourceId>)+4*sizeof(void*));
        for(const auto& owner:graph.owners)for(const auto& bank:owner.children)for(const auto& child:bank){
            capacity(1,sizeof(LayerGroupOwner::Children::value_type)+4*sizeof(void*));credit.charge(child.first.capacity());}
        for(const auto& attached:value.attached_backlogs){const auto& view=attached.view;
            capacity(view.pages.capacity(),sizeof(RuntimeSlotBacklogPage));
            for(const auto& bank:view.directional)capacity(bank.capacity(),sizeof(TextAlphaTween));
            for(const auto& page:view.pages){credit.charge(runtime_slot_backlog_source_bytes(page.source));
                capacity(page.voices.capacity(),sizeof(BacklogVoiceSpan));
                for(const auto& voice:page.voices)credit.charge(runtime_slot_backlog_tag_bytes(voice.voice));}
        }
    }
    bool has_unarchivable_layer_video(bool native_bows) const {
        if (video_layers.empty()) return false;
        if (!native_bows || script.video_wait()) return true;
        // Section 26 replays a layer's creation command from the beginning,
        // including finite movies that were still attached at EOF.
        std::size_t recorded = 0;
        for (const auto& [name, layer] : layers.entries()) {
            if (!video_layers.count(layer.id)) continue;
            const auto history = bows_stage_layers.find(name);
            if (history == bows_stage_layers.end()
                || std::none_of(history->second.begin(), history->second.end(), [&layer_name = name](const ScriptTag& tag) {
                    return tag.name == "video" && prepare_video_command(tag).layer == layer_name;
                }))
                return true;
            ++recorded;
        }
        return recorded != video_layers.size();
    }
    void require_slot_boundary(bool saving, bool native_bows, bool allow_frame_callback = false) const {
        require_surface_owner();
        if (!slot_options) throw std::logic_error("joint story slots require explicit RuntimeSlotOptions");
        // Fixed Rev3294 CommandSave and CommandLoad execute synchronously,
        // including from the Lua function of an ordinary script calllua.
        // A named BOWS operation can also run in the single onEnterFrame
        // callback at an ordinary wait. Its in-place replay keeps the Lua VM.
        const bool frame_slot = allow_frame_callback && native_bows
            && script_frame && script_stepping && callback_frames.size() == 1
            && callback_frames.front().slot == 0 && event_frames.empty()
            && !scene_transition && (script.status() == 1 || script.status() == 3);
        if ((runtime_owner && runtime_owner->slot_retiring_)
            || slot_busy || restore_preparing || retired || reading_script_resource || loading_asb_program
            || pending_script_load || audio_loading || editing_layer_state || consuming_sound_completions
            || consuming_video_completions || pumping_events || deferred_layer_events.replaying()
            || draining_layer_continuations || layer_tween_sequence.has_value() || layer_timeline.has_staged_update()
            || (!callback_frames.empty() && !frame_slot) || !slider_callback_frames.empty())
            throw std::logic_error("joint slots require an ordinary serial owner boundary");
        if (saving && !native_bows && buffered_layers()) {
            std::map<SceneNodeId, std::string_view> current_names;
            for (const auto& row : current_layers.entries())
                current_names.emplace(row.second.id, row.second.name);
            for (const auto& row : layers.entries()) {
                const auto previous = current_names.find(row.second.id);
                if (previous != current_names.end() && previous->second != row.second.name)
                    throw std::logic_error("portable slot cannot save differing current and next layer names between banks");
            }
        }
        // Native CSaveData archives no Lua filter. Tag, event and log filters stay
        // registrations of the live VM, which owner publication carries over.
        if (!native_commands.empty() || !lua_commands.empty() || !slider_callbacks.empty())
            throw std::logic_error("joint slots cannot archive arbitrary command or slider closures");
        if (saving && (native_layer_events.has_generic_callbacks()
            || pending_layer_events.has_generic_callbacks() || text_layers.has_generic_link_callbacks()))
            throw std::logic_error("joint slots cannot archive generic layer callbacks without a supported recipe wire");
        if(saving)for(const auto& binding : layer_property_banks) {
            const auto require_supported=[&](const LayerPropertyView& view) {
                if(binding.second.actual_group() && !needs_ordinary_slot_graph()) require_canonical_slot_group(binding.first,binding.second);
                if(!view.valid())throw std::logic_error("joint slot cannot archive an unavailable failed-copy property");
                const auto value=view.snapshot();
                if(!value.group_backlink.expired() && !binding.second.actual_group())
                    throw std::logic_error("joint slot wire cannot rebuild this Animation/Group alias graph");
                if(value.animation_state){
                    if(binding.second.has_actual_owner() || !value.group_backlink.expired()
                        || value.node.kind!=SceneNodeKind::group || !value.node.logical_envelope
                        || value.node.logical_envelope->kind!=SceneLogicalEnvelopeKind::anime_key0
                        || value.node.source_owner || value.surface.source_owner || value.cache.source_owner
                        || value.node.shader || !value.shader.shader.empty())
                        throw std::logic_error("joint slot wire cannot rebuild this Animation/Group alias graph");
                    const auto table=value.animation_state->read();
                    if(!table || table->frames.empty())
                        throw std::logic_error("joint slot wire cannot rebuild this Animation/Group alias graph");
                    for(const auto& entry:table->frames)if(entry.second){
                        const auto leaf=std::dynamic_pointer_cast<LayerPropertyChild>(entry.second->owner);
                        if(!leaf || !leaf->property(false).same_owner(leaf->property(true)))
                            throw std::logic_error("joint slot wire cannot rebuild this Animation/Group alias graph");
                        const auto frame_view=leaf->property(false);
                        if(!frame_view.valid() || !layer_property_owners->owns(frame_view))
                            throw std::logic_error("joint slot wire cannot rebuild this Animation/Group alias graph");
                        const auto frame_val=frame_view.snapshot();
                        if(frame_val.animation_state || !frame_val.group_backlink.expired()
                            || frame_val.node.kind!=SceneNodeKind::image || frame_val.node.logical_envelope
                            || frame_val.node.shader || !frame_val.shader.shader.empty())
                            throw std::logic_error("joint slot wire cannot rebuild this Animation/Group alias graph");
                        for(const auto& source:{frame_val.node.source_owner,frame_val.surface.source_owner,frame_val.cache.source_owner})
                            if(source && (source->editing() || (source->format()!=SurfaceSourceFormat::rgbx && source->format()!=SurfaceSourceFormat::rgba)))
                                throw std::logic_error("joint slot Source requires completed selected RGBX/RGBA storage");
                    }
                }
                for(const auto& source:{value.node.source_owner,value.surface.source_owner,value.cache.source_owner})
                    if(source && (source->editing() || (source->format()!=SurfaceSourceFormat::rgbx && source->format()!=SurfaceSourceFormat::rgba)))
                        throw std::logic_error("joint slot Source requires completed selected RGBX/RGBA storage");
            };
            require_supported(binding.second.current());
            if(!binding.second.current().same_owner(binding.second.next_readonly()))
                require_supported(binding.second.next_readonly());
        }
        if(saving && (backlog_preparing_activity || backlog_preparing_view))
            throw std::logic_error("joint slots cannot archive an uncompleted actual Backlog Enter prefix");
        const auto has_active_layer_shader = [&]() {
            const auto scene_has_shader = [](const Scene& scene) {
                bool found = false;
                scene.visit_owned_nodes([&](SceneNodeId, const SceneNode& node) {
                    if (node.shader) found = true;
                });
                return found;
            };
            if (scene_has_shader(layer_scene) || scene_has_shader(pending_layer_scene)) return true;
            for (const auto* states : {&layer_interactions, &pending_layer_interactions})
                for (const auto& entry : *states)
                    if (!entry.second.shader.read().shader.empty() || !entry.second.shader.read().constants.empty()
                        || !entry.second.shader.read().textures.empty())
                        return true;
            for (const auto& binding : layer_property_banks)
                for (const auto& view : {binding.second.current(), binding.second.next_readonly()})
                    if (view.valid()) {
                        const auto* value = view.value_readonly();
                        if (value && (value->node.shader || !value->shader.shader.empty()
                            || !value->shader.constants.empty() || !value->shader.textures.empty()))
                            return true;
                    }
            return false;
        };
        if (saving && (scene_transition || script.dialog_active() || modal_dialog.pending()
            || has_fullscreen_video() || has_unarchivable_layer_video(native_bows) || !video_completions.empty()
            || homing_glyph || active_glyph_homing || avoid_active
            || backlog_requested
            || !sliders.empty() || (!native_bows && has_active_layer_shader())
            || native_layer_events.has_active_dragging() || pending_layer_events.has_active_dragging()))
            throw std::logic_error("joint slots do not support this active presentation or callback state");
    }
    void initialize_slots(const RuntimeSlotOptions& options) {
        if (!options.preparation_bytes || options.preparation_bytes > std::size_t(2048) * 1024 * 1024
            || options.bootstrap_lua.size() > maximum_script_bytes
            || !options.thumbnail_width || !options.thumbnail_height
            || options.thumbnail_width > 1024 || options.thumbnail_height > 1024)
            throw std::invalid_argument("invalid joint slot preparation/bootstrap/thumbnail budgets");
        (void)runtime_slot_schema(options.compatibility, options.limits);
        if (options.store) {
            if (options.slot_namespace.empty() && !options.selected_directory)
                throw std::invalid_argument("story slot namespace is required");
            story_slot_store = std::make_unique<StorySlotStore>(options.store,
                options.slot_namespace, options.limits.slot, options.selected_directory);
        } else if (!options.slot_namespace.empty()) {
            throw std::invalid_argument("story slot namespace requires an explicit store");
        }
        slot_options = options;
    }
    void run_slot_bootstrap() {
        // Only this explicit embedding source runs in the new process. Packed
        // loader-time Lua is never replayed by a slot import.
        constexpr std::array<const char*,6> names{"engine","selenis","io","os","pluto","Pluto"};
        std::array<int,6> references{};
        for(unsigned i=0;i<names.size();++i) {
            lua_getglobal(lua,names[i]);references[i]=luaL_ref(lua,LUA_REGISTRYINDEX);
            lua_pushnil(lua);lua_setglobal(lua,names[i]);
        }
        restore_preparing=true;
        const int base=lua_gettop(lua);
        int status=luaL_loadbuffer(lua,slot_options->bootstrap_lua.data(),slot_options->bootstrap_lua.size(),"slot-bootstrap");
        if(!status)status=lua_pcall(lua,0,0,0);
        if(status)scratch.assign(lua_type(lua,-1)==LUA_TSTRING?string_arg(lua,-1):"non-string bootstrap error");
        lua_settop(lua,base);restore_preparing=false;
        for(unsigned i=0;i<names.size();++i) {
            lua_rawgeti(lua,LUA_REGISTRYINDEX,references[i]);lua_setglobal(lua,names[i]);
            luaL_unref(lua,LUA_REGISTRYINDEX,references[i]);
        }
        if(status)throw std::runtime_error(scratch);
    }
    static std::size_t slot_tag_bytes(const ScriptTag& tag) {
        std::size_t bytes = tag.name.size() + tag.source.size();
        for (const auto& field : tag.parameters) bytes += field.first.size() + field.second.size();
        return bytes;
    }
    void slot_file_notification(int slot, std::string_view file) {
        if (event_handlers[slot].empty()) return;
        event_frames.emplace_back();
        try {
            event_frames.back().parameters.emplace("file", std::string(file));
            notify_handler(slot, &event_frames.back().parameters);
            event_frames.pop_back();
        } catch (...) { event_frames.pop_back(); throw; }
    }
    RuntimeSlotState capture_slot(std::uint64_t generation, SlotDisplayMetadata display, SlotRecord* out_record = nullptr) {
        const auto& limits = slot_options->limits;
        if (slot_capture_sequence == UINT64_MAX) throw std::overflow_error("slot capture sequence exhausted");
        RuntimeSlotState result;
        result.header.compatibility = slot_options->compatibility;
        result.header.generation = generation;
        result.header.capture_point = slot_capture_sequence + 1;
        const auto now = script_clock_recorded ? std::uint64_t(script_now) : host->milliseconds();
        if (now > UINT32_MAX) throw std::out_of_range("joint slot requires a uint32 logical clock");
        result.header.logical_time_us = now * 1000;
        display.capture_point = result.header.capture_point;
        result.display = std::move(display);
        PortableScriptCaptureBindings sounds;
        if(!backlog_previous_status && !hide_previous_status && !project_message_hidden)
            result.script = export_portable_script_state(script, commands, variables, limits.script.state, &sounds);
        PortableImageCapture images(limits.images);
        // One old-owner snapshot; Source admissions below add only new catalog and pixel-copy peaks.
        SlotPreparationCredit source_credit{slot_options->preparation_bytes,slot_live_preparation_bytes()};
        {
            std::vector<const RgbaImage*> to_prehash;
            const auto collect_scene = [&](const Scene& scene) {
                scene.visit_owned_nodes([&](SceneNodeId, const SceneNode& node) {
                    if (node.source_owner && !node.source_owner->editing()) {
                        if (auto rgba = node.source_owner->sample().rgba) to_prehash.push_back(rgba.get());
                    } else if (node.image) {
                        to_prehash.push_back(node.image.get());
                    }
                });
            };
            collect_scene(layer_scene);
            collect_scene(pending_layer_scene);
            for (const auto& item : layer_property_banks) {
                for (const auto& view : {item.second.current(), item.second.next_readonly()}) {
                    if (!view.valid()) continue;
                    const auto snap = view.snapshot();
                    for (const auto* s : {&snap.node.source_owner, &snap.surface.source_owner, &snap.cache.source_owner}) {
                        if (*s && !(*s)->editing()) {
                            if (auto rgba = (*s)->sample().rgba) to_prehash.push_back(rgba.get());
                        }
                    }
                    for (const auto* img : {&snap.node.image, &snap.surface.image, &snap.cache.image}) {
                        if (*img) to_prehash.push_back(img->get());
                    }
                }
            }
            prehash_portable_images(to_prehash);
        }
        RuntimeSlotSourceCapture source_owners(result.views.ordinary,images,[&](std::size_t bytes){source_credit.charge(bytes);});
        capture_ordinary_slot_sources(source_owners);
        PortableTextCaptureBindings text_ids;
        result.text = export_portable_text_state(text_layers, images,
#ifdef SELENIS_FREETYPE
            resource_fonts.get(),
#else
            nullptr,
#endif
            &text_ids, limits.text.state);
        PortableSceneCaptureBindings scene_ids;
        std::set<SceneNodeId> ui_roots;
        for(const auto& binding:backlog_roots)ui_roots.insert(binding.first);
        for(const auto& outgoing:backlog_outgoing_text)if(outgoing.root)ui_roots.insert(*outgoing.root);
        std::array<LayerInteractionStates,2> projected_backlog_interactions;
        std::array<const LayerInteractionStates*,2> interactions{
            &layer_interactions, &pending_layer_interactions};
        const auto capture_scene = [&](const Scene& source, unsigned bank) {
            const auto has_emote = std::any_of(layer_property_banks.begin(), layer_property_banks.end(),
                [&](const auto& binding) { return binding.second.actual_emote() && source.contains(binding.first); });
            if (backlog_roots.empty() && !has_emote)
                return source_owners.scene(source,scene_ids,limits.scene,ui_roots,&result.views.ordinary.scene_sources[bank]);
            Scene projected(layer_scene_policy);
            if (has_emote) {
                // Display may have completed the shared player's frame in just
                // one Scene. Save each selected cell's completed publication
                // without drawing or advancing either player's clock.
                auto snapshot = source.export_checkpoint();
                for (auto& entry : snapshot.nodes) {
                    entry.node = source.node(entry.id);
                    const auto binding = layer_property_banks.find(entry.id);
                    if (binding == layer_property_banks.end() || !binding->second.actual_emote()) continue;
                    const auto selected = bank ? binding->second.next_readonly() : binding->second.current();
                    if (!selected.valid()) throw std::logic_error("slot E-mote placement lacks a selected property");
                    auto output = selected.value_readonly()->node;
                    output.properties.z = entry.node.properties.z;
                    output.properties.sibling_name = entry.node.properties.sibling_name;
                    output.properties.sibling_kind = entry.node.properties.sibling_kind;
                    entry.node = std::move(output);
                }
                auto edit = projected.stage_preserved_edit({}, snapshot.nodes, snapshot.next_sequence);
                if (!projected.commit_edit(std::move(edit))) throw std::logic_error("private E-mote slot projection became stale");
            } else {
                projected.copy_from(source, SceneRenderStateCopy::shared);
            }
            if (!backlog_roots.empty()) {
                // Capture completed scroll rows without evaluating live owners.
                projected_backlog_interactions[bank] = *interactions[bank];
                project_actual_backlog_positions(projected, &projected_backlog_interactions[bank]);
                interactions[bank] = &projected_backlog_interactions[bank];
            }
            return source_owners.scene(projected,scene_ids,limits.scene,ui_roots,&result.views.ordinary.scene_sources[bank]);
        };
        result.scenes[0] = capture_scene(layer_scene, 0);
        result.scenes[1] = capture_scene(pending_layer_scene, 1);
        RuntimeSlotViewTextCapture view_texts(primary_text_owner,text_ids,result.views,images,
#ifdef SELENIS_FREETYPE
            resource_fonts.get(),
#else
            nullptr,
#endif
            limits.text.state);
        const auto property_locator=[&](const LayerPropertyView& value){
            std::vector<RuntimeSlotPropertyLocator> rows;
            for(const auto& item:layer_property_banks)for(unsigned bank=0;bank<(buffered_layers()?2u:1u);++bank){
                const auto& scene=bank?pending_layer_scene:layer_scene;
                const auto cell=bank?item.second.next_readonly():item.second.current();
                if(scene.contains(item.first) && cell.same_owner(value))rows.push_back({scene_ids.nodes.at(item.first),bool(bank)});
            }
            std::sort(rows.begin(),rows.end(),[](const auto& a,const auto& b){return std::tie(a.node,a.next)<std::tie(b.node,b.next);});return rows;
        };
        const auto event_locator=[&](const std::shared_ptr<LayerEventHolder>& value){
            std::vector<RuntimeSlotPropertyLocator> rows;
            for(unsigned bank=0;bank<(buffered_layers()?2u:1u);++bank){const auto& scene=bank?pending_layer_scene:layer_scene;const auto& events=bank?pending_layer_events:native_layer_events;
                scene.visit_owned_nodes([&](SceneNodeId id,const SceneNode&){const auto holder=events.holder(id);if(holder && holder->same_owner(*value))rows.push_back({scene_ids.nodes.at(id),bool(bank)});});}
            std::sort(rows.begin(),rows.end(),[](const auto& a,const auto& b){return std::tie(a.node,a.next)<std::tie(b.node,b.next);});return rows;
        };
        RuntimeSlotViewPropertyCapture property_cells(result.views,images,layer_property_owners,property_locator,event_locator,limits.scene);
        result.views.directional=backlog_directional;
        if(!backlog_outgoing_text.empty())result.views.version=3;
        if(result.views.version<2 && std::any_of(backlog_directional.begin(),backlog_directional.end(),[](const auto& bank){return !bank.empty();}))result.views.version=2;
        for(const auto& origin:history_font_origin_epochs){
            const auto epoch=text_layers.actual_timeline().owner_page_generation(origin.first);
            if(!epoch || *epoch!=origin.second || !text_ids.owners.count(origin.first))continue;
            const auto reference=view_texts.reference(primary_text_owner,origin.first,*epoch);
            const auto found=std::find_if(result.text.text.messages.begin(),result.text.text.messages.end(),[&](const auto& m){return m.owner==reference.owner;});
            if(found!=result.text.text.messages.end() && found->name)result.views.history_font_origins.push_back(reference);
        }
        std::sort(result.views.history_font_origins.begin(),result.views.history_font_origins.end(),[](const auto& a,const auto& b){return a.owner<b.owner;});
        if(backlog_previous_status || (backlog_view && backlog_view->active() && !backlog_bound_root)){
            const auto activity=backlog_text_activity;
            if(!activity || !activity->resident || !backlog_previous_status || !backlog_view || !backlog_view->active()
                || activity->view.lock()!=backlog_view || !actual_backlog_receiver_current(*activity)
                || activity->resident->kind()!=ScriptResidentKind::backlog || activity->resident->previous_status()!=*backlog_previous_status
                || hide_previous_status || project_message_hidden || activity->source_preparing)
                throw std::logic_error("slot Backlog activity lacks its complete actual single-view producer");
            RuntimeSlotResidentView resident;resident.script={1,activity->resident->kind(),activity->resident->previous_status(),activity->resident->entry_clock(),activity->resident->previous_touch_hold()};
            const auto epoch=activity->receiver->actual_timeline().owner_page_generation(activity->message);
            const auto source_epoch=activity->source->actual_timeline().owner_page_generation(activity->source_message);
            if(!epoch || !source_epoch)throw std::logic_error("slot Backlog lost an actual current receiver");
            resident.receiver=view_texts.reference(activity->receiver,activity->message,*epoch);
            const auto source=view_texts.reference(activity->source,activity->source_message,*source_epoch);
            std::optional<PortableSceneNodeId> source_root;if(activity->source_root)source_root=scene_ids.nodes.at(*activity->source_root);
            resident.backlog=capture_runtime_slot_backlog_view(backlog_view->snapshot(),view_texts,source,source_root);
            if(activity->root){
                const auto bank=layer_property_banks.find(*activity->root);
                if(bank==layer_property_banks.end() || !bank->second.current_only()
                    || !bank->second.current().same_owner(bank->second.next_readonly())
                    || !bank->second.current().same_owner(activity->text_template->current)
                    || backlog_bound_root!=activity->root || backlog_roots.at(*activity->root)!=backlog_view)
                    throw std::logic_error("slot Backlog root is not the same installed current-only property cell");
                resident.root=scene_ids.nodes.at(*activity->root);
            } else {
                (void)capture_runtime_slot_overlay_position(activity->text_template->current,layer_property_owners);
                resident.position=property_cells.reference(activity->text_template->current);
            }
            result.views.resident=std::move(resident);result.views.version=3;
            const auto context=RuntimeResidentAccess::capture(activity->resident,1);
            result.script=export_portable_script_state(script,commands,variables,context,limits.script.state,&sounds);
        }else if(hide_previous_status || project_message_hidden){
            const auto activity=hide_text_activity;
            if(!activity || !activity->resident || !hide_previous_status || !project_message_hidden
                || activity->receiver!=primary_text_owner
                || activity->resident->kind()!=ScriptResidentKind::hide || activity->resident->previous_status()!=*hide_previous_status
                || backlog_previous_status || (backlog_view && backlog_view->active() && !backlog_bound_root))
                throw std::logic_error("slot Hide lacks its actual single-view effect receiver");
            const auto epoch=activity->receiver->actual_timeline().owner_page_generation(activity->message);
            if(!epoch || *epoch!=activity->page_generation || activity->receiver->actual_timeline().message_owner(activity->receiver->actual_timeline().selected_message())!=activity->message)
                throw std::logic_error("slot Hide receiver was replaced after its actual effect producer");
            RuntimeSlotResidentView resident;resident.script={1,activity->resident->kind(),activity->resident->previous_status(),activity->resident->entry_clock(),activity->resident->previous_touch_hold()};
            resident.receiver=view_texts.reference(activity->receiver,activity->message,*epoch);
            if(activity->root){if(!message_roots.count(*activity->root) || message_roots.at(*activity->root)!=activity->message || !layer_scene.contains(*activity->root))throw std::logic_error("Hide lost its actual message root");resident.root=scene_ids.nodes.at(*activity->root);}
            result.views.resident=std::move(resident);if(result.views.version<2)result.views.version=2;
            const auto context=RuntimeResidentAccess::capture(activity->resident,1);
            result.script=export_portable_script_state(script,commands,variables,context,limits.script.state,&sounds);
        }

        check_temporary_drag_latches(hide_drag_latches);
        for(const auto& held:hide_drag_latches){RuntimeSlotTemporaryDragCell row;
            row.event=property_cells.event_reference(held.holder);row.original_draggable=held.original_draggable;
            for(const auto& binding:held.bindings)row.bindings.push_back({binding.property.valid()?property_cells.reference(binding.property):0,binding.next});
            result.views.temporary_drag.push_back(std::move(row));result.views.version=3;
        }

        if(!backlog_outgoing_text.empty()) {
            if(backlog_outgoing_text.size()>maximum_text_manager_owners)
                throw std::length_error("outgoing Backlog archive exceeds its actual owner bound");
            result.views.version=3;result.views.outgoing_backlog.reserve(backlog_outgoing_text.size());
            for(const auto& outgoing:backlog_outgoing_text) {
                if(!outgoing.owner || outgoing.owner==primary_text_owner
                    || outgoing.owner->actual_timeline().property_factory()!=layer_property_owners
                    || !layer_property_owners->owns(outgoing.property))
                    throw std::logic_error("outgoing Backlog archive lost its actual Text/property owners");
                const auto epoch=outgoing.owner->actual_timeline().owner_page_generation(outgoing.message);
                if(!epoch || outgoing.owner->actual_timeline().message_owner(
                    outgoing.owner->actual_timeline().selected_message())!=outgoing.message)
                    throw std::logic_error("outgoing Backlog archive lost its actual named CURRENT receiver");
                RuntimeSlotBacklogOutgoing value;
                value.receiver=view_texts.reference(outgoing.owner,outgoing.message,*epoch);
                value.position=property_cells.reference(outgoing.property);
                // A deleted Scene identity never reappears in this owner. Keep
                // its real position lease for the existing overlay fallback.
                if(outgoing.root){const auto mapped=scene_ids.nodes.find(*outgoing.root);
                    if(mapped!=scene_ids.nodes.end())value.root=mapped->second;}
                result.views.outgoing_backlog.push_back(std::move(value));
            }
        }
        for(const auto& binding:backlog_roots){
            const auto found=backlog_root_activities.find(binding.first);
            if(found==backlog_root_activities.end() || !found->second)
                throw std::logic_error("attached Backlog lacks its actual activity owner");
            const auto& activity=*found->second;
            if(result.views.resident && result.views.resident->backlog && result.views.resident->root==scene_ids.nodes.at(binding.first)) {
                if(found->second!=backlog_text_activity || binding.second!=backlog_view)
                    throw std::logic_error("selected root resolved to another Backlog activity");
                continue;
            }
            if(activity.resident || activity.source_preparing || activity.root!=binding.first
                || activity.view.lock()!=binding.second || !binding.second->active()
                || !actual_backlog_receiver_current(activity))
                throw std::logic_error("attached Backlog has an incomplete or foreign producer");
            const auto epoch=activity.receiver->actual_timeline().owner_page_generation(activity.message);
            const auto source_epoch=activity.source->actual_timeline().owner_page_generation(activity.source_message);
            if(!epoch || !source_epoch)throw std::logic_error("attached Backlog lost its actual Text identities");
            RuntimeSlotAttachedBacklog value;value.root=scene_ids.nodes.at(binding.first);
            value.receiver=view_texts.reference(activity.receiver,activity.message,*epoch);
            const auto source=view_texts.reference(activity.source,activity.source_message,*source_epoch);
            std::optional<PortableSceneNodeId> source_root;if(activity.source_root)source_root=scene_ids.nodes.at(*activity.source_root);
            value.view=capture_runtime_slot_backlog_view(binding.second->snapshot(),view_texts,source,source_root);
            if(value.view.options.mode!=BacklogViewMode::scroll)throw std::logic_error("attached Backlog is not a real scroll producer");
            result.views.attached_backlogs.push_back(std::move(value));
        }
        std::sort(result.views.attached_backlogs.begin(),result.views.attached_backlogs.end(),[](const auto& a,const auto& b){return a.root<b.root;});
        if(!result.views.attached_backlogs.empty())result.views.version=3;

        // Filter only story-owned typed banks after both ordinary and resident
        // capture paths have produced the same actual Script values.
        // Official ordinary story snapshots exclude main g./s./t.; the Bridge
        // typed wire preserves actual types rather than claiming native bytes.
        for (auto it = result.script.variables.entries.begin(); it != result.script.variables.entries.end();) {
            if (!variable_state_exports(it->first)) it = result.script.variables.entries.erase(it);
            else ++it;
        }
        const auto registered = script.registered_programs(limits.program_bytes);
        for (const auto& logical : result.script.programs) {
            const auto found = std::find_if(registered.begin(), registered.end(), [&](const auto& p) {
                return p.name == logical.source_name;
            });
            if (found == registered.end()) throw std::logic_error("slot script registry is incomplete");
            result.programs.push_back({logical.id, found->name, found->blocks, found->labels});
        }
        // Immediate mode has one actual Scene/name bank. Do not pair its
        // live names with the unused empty pending Scene or fabricate a fork.
        result.layer_trees[0] = export_portable_layer_tree_state(
            buffered_layers() ? current_layers : layers, scene_ids, limits.layer_tree);
        if (buffered_layers())
            result.layer_trees[1] = export_portable_layer_tree_state(layers, scene_ids, limits.layer_tree);
        for (const auto& finish : sound_finish_events) {
            if (!sounds.sounds.count(finish.first)) {
                std::uint64_t next = 1;
                for (const auto& binding : sounds.sounds) next = std::max(next, binding.second + 1);
                sounds.sounds.emplace(finish.first, next);
            }
        }
        result.audio = export_service_audio_state(audio, &sounds.sounds, limits.audio.state);
        result.random = export_portable_random_state(random_generator, limits.random.state);
        auto& extra = result.extras;
        capture_ordinary_slot_graph(result,property_cells,scene_ids,source_owners);
#if SELENIS_HAS_SERICA
        std::size_t emote_state_bytes=0;
        for(const auto& binding:layer_property_banks)if(const auto emote=binding.second.actual_emote()) {
            RuntimeSlotEmoteLayer row;row.current=capture_slot_emote_bank(emote->surface(false),emote->property(false));
            emote_state_bytes+=row.current.state.size();
            if(emote->distinct()) {row.next=capture_slot_emote_bank(emote->surface(true),emote->property(true));emote_state_bytes+=row.next->state.size();}
            if(emote_state_bytes>(16u<<20))throw std::length_error("slot E-mote state total exceeds 16 MiB");
            extra.emote_layers.emplace(scene_ids.nodes.at(binding.first),std::move(row));
        }
#endif
        for(const auto& binding:layer_property_banks) if(result.views.ordinary.owners.empty()) if(const auto group=binding.second.actual_group()) {
            require_canonical_slot_group(binding.first,binding.second);
            extra.actual_group_memberships.emplace(scene_ids.nodes.at(binding.first),
                &group->named_children(false)==&group->named_children(true));
        }
        extra.layer_bank_policy = buffered_layers() ? RuntimeSlotLayerBankPolicy::buffered
            : RuntimeSlotLayerBankPolicy::current_only;
        PortableLayerTimelineCaptureBindings activity_ids;
        extra.timeline=export_portable_layer_timeline_state(layer_timeline,scene_ids,limits.timeline,&activity_ids);
        for(const auto& recovery : layer_tween_continuations) {
            if (!recovery.action || !layer_timeline.can_continue(recovery.token))
                throw std::logic_error("slot activity recovery has no live owning Queue/action");
            extra.layer_tween_recoveries.push_back({activity_ids.queues.at(recovery.token.queue_id()),
                *recovery.action,recovery.attempted});
        }
        std::sort(extra.layer_tween_recoveries.begin(),extra.layer_tween_recoveries.end(),
            [](const auto& a,const auto& b){return a.activity<b.activity;});
        extra.version = 6;
        const std::array<const LayerEventRegistry*,2> listeners{&native_layer_events,&pending_layer_events};
        for (unsigned bank = 0; bank < 2; ++bank) {
            for (const auto& entry : *interactions[bank]) {
                const auto& value = entry.second;
                const auto peer = interactions[1-bank]->find(entry.first);
                if (peer != interactions[1-bank]->end() && peer->second.fade_alpha != value.fade_alpha)
                    throw std::logic_error("wrapper fade alpha differs between current and next");
                if (value.fade_alpha != 1) {
                    const auto id = scene_ids.nodes.at(entry.first);
                    const auto inserted = extra.layer_fade_alpha.emplace(id, value.fade_alpha);
                    if (!inserted.second && inserted.first->second != value.fade_alpha)
                        throw std::logic_error("wrapper fade alpha differs between current and next");
                    extra.version = 7;
                }
                extra.interactions[bank].emplace(scene_ids.nodes.at(entry.first), RuntimeSlotLayerInteraction{
                    value.threshold,value.color_multiply,value.drag_area,value.surface_width,value.surface_height,
                    value.filled_alpha,value.transform});
            }
            for (const auto& entry : listeners[bank]->snapshot().nodes)
                extra.layer_events[bank].emplace(scene_ids.nodes.at(entry.node), RuntimeSlotLayerListeners{
                    entry.callbacks,entry.state.enabled,entry.state.draggable});
        }
        for (const auto& root : message_roots)
            extra.message_roots.emplace(scene_ids.nodes.at(root.first),text_ids.owners.at(root.second));
        for (const auto& presentation : message_presentations)
            extra.message_presentations.emplace(text_ids.owners.at(presentation.first),
                RuntimeSlotMessagePresentation{presentation.second.properties,presentation.second.transform});
        for (const auto id : forked_layer_states) extra.forked_layer_states.insert(scene_ids.nodes.at(id));
        extra.layer_publication_pending = layer_publication_pending;
        extra.skip = skip; extra.automode = automode; extra.autosave_mode = autosave.mode();
        extra.runtime_clock_recorded = script_clock_recorded;
        extra.input_settings = input_controller.settings(); extra.input_transform = input_controller.transform_settings();
        extra.debug_skip_target = debug_skip_target; extra.mouse_autohide = mouse_command.autohide;
        extra.click_waiting = click_waiting; extra.hide_allowed = hide_allowed; extra.rclick_allowed = rclick_allowed;
        extra.project_message_hide = project_message_hide; extra.hide_uses_alpha = hide_uses_alpha;
        extra.hide_touch_hold = hide_touch_hold;
        extra.exec_menu_transition=exec_menu_transition;extra.exec_menu_requested_at=exec_menu_requested_at;
        extra.touch_keys=key_input.touch_keys();
        extra.key_configuration = key_configuration.snapshot(); extra.key_events = key_events.snapshot();
        extra.mode_events = mode_events.snapshot().blocks;
        const auto window = window_events.snapshot();
        extra.window_default = window.default_block; extra.window_events = window.keyed;
        extra.event_handlers = event_handlers;
        extra.events=events.capture_state();
        extra.deferred_events=deferred_layer_events.capture_state();
        for (const auto& glyph : glyph_configurations) {
            const auto& g = glyph.second;
            extra.glyph_configurations.emplace(glyph.first,RuntimeSlotGlyphConfiguration{
                g.enabled,g.rp_enabled,g.homing,g.layer,g.rp_layer,g.left,g.top,g.rp_left,g.rp_top});
        }
        extra.active_glyph = active_glyph; extra.macro_files = macros.files(); extra.magic_paths = magic_paths.snapshot();
        const auto marks = read_tracking.snapshot();
        extra.read_tracking_enabled = marks.enabled; extra.last_already_read = marks.last_already_read;
        extra.read_marks = marks.history;
        extra.saved_seplay = saved_seplay.snapshot();
        for (const auto& finish : sound_finish_events)
            extra.sound_finishes.emplace(sounds.sounds.at(finish.first),finish.second.block);
        auto& history = extra.history;
        const auto backlog_values = backlog.snapshot();
        history.pages = backlog_values.pages; history.write_enabled = backlog_values.write_enabled;
        history.include_font = backlog_values.include_font; history.menu_allowed = backlog_values.menu_allowed;
        for (const auto& [name, page] : pending_history) history.pending.emplace(name, page.capture());
        history.message_layer = backlog_message_layer; history.layer_name = backlog_layer_name;
        history.message_layer_configured = backlog_message_layer_configured;
        for (const auto& [name, icon] : backlog_icons)
            if (icon.enabled && !icon.layer.empty()) history.icons.emplace(name, icon.layer);
        history.hide_layers = backlog_hide_layers;
        history.version = history.icons.empty() && history.hide_layers.empty()
            && !(history.message_layer_configured && history.message_layer.empty()) ? 3 : 4;
        history.scroll_options = backlog_scroll_options; history.template_geometry = history_text_template.geometry;
        history.template_fonts = history_text_template.fonts;
        if (backlog_bound_root) history.bound_root = scene_ids.nodes.at(*backlog_bound_root);
        { // The shared project container always owns a same-capture thumbnail.
            const auto w = screen_dimensions ? static_cast<unsigned>(screen_dimensions->width) : slot_options->thumbnail_width;
            const auto h = screen_dimensions ? static_cast<unsigned>(screen_dimensions->height) : slot_options->thumbnail_height;
            // This is a screen preview, so ordinary Square/additive content
            // composites onto an explicit opaque black destination.
            const auto frame = render_cpu(ordinary_frame(layer_scene,w,h,{0,0,0,1},{},0,0,true,{},{},false,nullptr,false),layer_scene_policy.render);
            auto picture=std::make_shared<RgbaImage>(slot_thumbnail(frame,
                slot_options->thumbnail_width,slot_options->thumbnail_height,layer_scene_policy.render));
            result.header.thumbnail_image=images.add(picture);
            result.header.thumbnail_capture_point=result.header.capture_point;
        }
        if (!extra.emote_layers.empty()) {
            const bool has_collection = std::any_of(extra.emote_layers.begin(), extra.emote_layers.end(),
                [](const auto& entry) {
                    const auto& layer = entry.second;
                    return !layer.current.library_keys.empty() || (layer.next && !layer.next->library_keys.empty());
                });
            extra.version = has_collection ? 10 : 9;
        }
        result.images=images.snapshot();
        // Intrinsic color pixels avoid an unbounded external image decoder on
        // restore, including JPEG's codec-owned workspace. A validated encoded
        // gray8 source retains its resource provenance for mask admission.
        const auto captured_images=images.bindings();
        for(auto& image:result.images.images) if(image.source==PortableImageSource::resource) {
            const auto owner_ptr=captured_images.at(image.id);
            const auto& owner=*owner_ptr;
            if(!owner.opaque_gray8_source) {
                image.source=PortableImageSource::rgba;image.resource.clear();image.pixels=owner.pixels;
                image.source_owner=owner_ptr;
                if (owner.immutable_self.lock().get() == &owner
                    && owner.has_immutable_rgba_sha1 && image.rgba_sha1.size() == 40
                    && std::memcmp(owner.immutable_rgba_sha1.data(), image.rgba_sha1.data(), 40) == 0) {
                    if (owner.immutable_zlib_bytes) {
                        image.cached_zlib_bytes = owner.immutable_zlib_bytes;
                        std::memcpy(image.cached_zlib_sha1.data(), image.rgba_sha1.data(), 40);
                    }
                }
            }
        }
        auto record=runtime_slot_record(result,slot_options->compatibility,limits);
        if(out_record)*out_record=std::move(record);
        slot_capture_sequence=result.header.capture_point;
        return result;
    }
    std::unique_ptr<Impl> prepare_slot_owner(const RuntimeSlotState& saved, SlotPreparationCredit& credit) {
        if (!saved.extras.emote_layers.empty() && !rebuild_options.enable_psb_emote)
            throw std::logic_error("story slot requires the Serica PSB backend");
        const auto& limits=slot_options->limits;
        if(!saved.views.ordinary.intermediate_receivers.empty() && !rebuild_options.layer_gpu_renderer)
            throw std::logic_error("joint slot intermediate receivers require the actual destination GPU service");
        const auto expected_bank_policy = buffered_layers() ? RuntimeSlotLayerBankPolicy::buffered
            : RuntimeSlotLayerBankPolicy::current_only;
        if (saved.extras.layer_bank_policy != expected_bank_policy)
            throw std::logic_error("joint slot layer bank policy differs from this Runtime profile");
        // Runtime owns filled-solid color in tint, unlike the independent
        // typed Scene source. Reject an archive that would bypass its effect
        // source admission before opening any image/audio resource.
        for(const auto& bank:saved.scenes)for(const auto& node:bank.nodes)
            if(node.kind==SceneNodeKind::solid && (node.style.negative || node.style.grayscale))
                throw std::logic_error("joint Runtime solid effect color-source provenance is unsupported");
        if(saved.extras.exec_menu_transition && saved.extras.exec_menu_transition->action==ExecAction::backlog
            && !screen_dimensions)
            throw std::logic_error("pending Exec backlog requires the destination logical Stage viewport");
        auto options=rebuild_options;
        options.variable_persistence.reset(); options.system_configuration.reset(); options.story_slots.reset();
        options.enable_readonly_lua_io=false;
        options.enable_lua_system_services=false; options.initialize_lua_platform_variables=false;
        options.enable_lua_pluto=false; options.lua_pluto_write_format=LuaPlutoWriteFormat::native_data_le64;
        struct ResidentPreparationReservation {
            SlotPreparationCredit& credit;std::size_t bytes=0;
            ~ResidentPreparationReservation(){release();}
            void reserve(std::size_t amount){
                if(amount>std::numeric_limits<std::size_t>::max()-bytes)throw std::length_error("resident preparation total overflow");
                credit.charge(amount);bytes+=amount;
            }
            void release() noexcept {credit.charged-=bytes;bytes=0;}
        } resident_preparation{credit},outgoing_preparation{credit};
        auto next=std::make_unique<Impl>(host,mounted_resources,std::move(options),true,idle_file_pixel_budget);
        next->runtime_owner=runtime_owner; next->restore_preparing=true; next->slot_options=slot_options;
        next->rebuild_options=rebuild_options;
        next->magic_paths.restore_snapshot(saved.extras.magic_paths);
        auto image_owners=prepare_portable_images(saved.images,[&](std::string_view key) {
            const auto found=std::find_if(saved.images.images.begin(),saved.images.images.end(),
                [&](const auto& image){return image.source==PortableImageSource::resource && image.resource==key;});
            if(found==saved.images.images.end())throw std::logic_error("slot resource image has no declared owner");
            const auto expected=std::size_t(found->width)*found->height*4;
            const auto available=credit.available(2*expected);
            SlotResourceView view(mounted_resources,lua_io_store,available/4);
            const auto encoded=view.read(key);
            if(!encoded)throw std::runtime_error("slot image resource is absent");
            auto image_limits=next->layer_image_limits.image;
            image_limits.max_rgba_bytes=std::min(image_limits.max_rgba_bytes,expected);
            image_limits.max_preparation_bytes=available;
            auto image=decode_image(*encoded,image_limits);
            if(image.pixels.capacity()>expected)credit.charge(image.pixels.capacity()-expected);
            return image;
        },limits.images);
        credit.charge(image_owners.metadata_bytes());
        ResidentPreparationReservation source_preparation{credit};
        std::size_t source_peak=0;
        runtime_slot_backlog_add(source_peak,saved.views.ordinary.sources.size(),
            sizeof(RuntimeSlotPreparedSources::value_type)+8*sizeof(void*));
        for(const auto& row:saved.views.ordinary.sources){const auto& image=image_owners.at(row.image);
            runtime_slot_backlog_add(source_peak,image->pixels.size());}
        // Rebuilt immutable images coexist with a complete mutable copy. The
        // existing Surface manager separately admits every owner before copying.
        source_preparation.reserve(source_peak);
        RuntimeSlotPreparedSources source_owners;
        if (!saved.views.ordinary.sources.empty()) {
            // A reconstructed Runtime creates its SurfaceCache lazily. Restore
            // mutable Sources into that new owner's real manager before use.
            source_owners=prepare_runtime_slot_sources(saved.views.ordinary,image_owners,next->surface_cache(),
                [&](std::size_t extra){source_preparation.reserve(extra);});
        }
        PortableAudioResourceSources sound_sources;
        for (const auto& source : saved.audio.sources) if (source.origin.kind==AudioSourceKind::resource) {
            const auto available=credit.available();
            SlotResourceView view(mounted_resources,lua_io_store,available/4);
            auto decode_limits=next->audio_limits.decode;
            decode_limits.maximum_encoded_bytes=std::min(decode_limits.maximum_encoded_bytes,available/4);
            auto resolved=resolve_sound_resource(view,source.origin.resource_key,
                saved.audio.output_sample_rate,false,decode_limits,
                AudioPreparationBudget{credit.maximum-available,credit.maximum},
                source.origin.continuation ? SoundResourceContinuation::discover
                                           : SoundResourceContinuation::single_file, SoundResourceStorage::playback);
            const auto actual=resolved.pcm.storage().total();
            // Windowed readers are shared across the prepared source table and
            // imported track; materialized samples are copied by the importer.
            credit.charge(actual);
            if (!resolved.pcm.windowed) credit.charge(actual);
            auto origin = resolve_audio_source_identity(resolved.source);
            if (!same_audio_source(origin, source.origin))
                throw std::invalid_argument("saved audio resource identity changed");
            sound_sources.emplace(source.id, PortableAudioDecodedResource{std::move(origin), std::move(resolved.pcm)});
        }
        next->audio.prepare_handle_adoption(audio);
        next->audio.fades()->prepare_registration_adoption(*audio.fades());
        auto audio_import=prepare_portable_audio_import(next->audio,*next->audio.fades(),saved.audio,sound_sources,limits.audio.state);
        const auto sound_bindings=audio_import.bindings();
        audio_import.publish(next->audio,*next->audio.fades());
        next->audio.set_output_muted(audio.output_muted());
        PortableTextEnvironment environment{next->history_text_template.layout,next->history_text_template.font,
            next->history_text_template.select_font,nullptr,next->layer_property_owners,
            next->history_text_template.fresh_font};
#ifdef SELENIS_FREETYPE
        if((saved.text.layout_mode==PortableTextLayoutMode::selector
            || std::any_of(saved.views.containers.begin(),saved.views.containers.end(),[](const auto& c){return c.text.layout_mode==PortableTextLayoutMode::selector;})) && !next->resource_fonts)
            next->resource_fonts=std::make_unique<FreeTypeFont>(
                [owner=next.get()](std::string_view path) { return owner->read_font_face(path); },
                FreeTypeFontOptions{FreeTypeFontProfile::observedCellNoHinting,0,
                    next->rebuild_options.resource_font_limits,next->rebuild_options.resource_missing_glyph_policy},
                [owner=next.get()](std::string_view path) { return owner->font_face_identity(path); });
        environment.fonts=next->resource_fonts.get();
#endif
        auto text_import=prepare_portable_text_layers(saved.text,image_owners,environment,limits.text.state);
        const auto text_bindings=text_import.owners;
        next->text_layers.swap(*text_import.text);
        RuntimeSlotPreparedViewTexts view_texts;view_texts.emplace(1,RuntimeSlotPreparedViewText{next->primary_text_owner,text_bindings});
        prepare_runtime_slot_view_texts(saved,image_owners,environment,limits.text.state,view_texts);
        for(const auto& c:view_texts)if(c.first!=1){next->prepare_text_manager_registration();next->register_text_manager_owner(c.second.text);}
        PortableSceneBindings node_bindings;
        SceneNodeId fresh=1;
        for(const auto& bank:saved.scenes) for(const auto& node:bank.nodes)
            if(!node_bindings.nodes.count(node.id)) node_bindings.nodes.emplace(node.id,fresh++);
        for(const auto& target:saved.views.ordinary.tween_targets)
            if(!node_bindings.nodes.count(target.first))node_bindings.nodes.emplace(target.first,fresh++);
        if(!saved.scenes[0].programs.empty() || !saved.scenes[1].programs.empty())
            throw std::logic_error("stable joint slots cannot yet rebuild custom shader registry owners");
        for(unsigned bank=0;bank<2;++bank) {
            auto& scene=bank?next->pending_layer_scene:next->layer_scene;
            auto bank_bindings=node_bindings;
            for(auto it=bank_bindings.nodes.begin();it!=bank_bindings.nodes.end();) {
                if(std::none_of(saved.scenes[bank].nodes.begin(),saved.scenes[bank].nodes.end(),
                    [&](const auto& node){return node.id==it->first;}))it=bank_bindings.nodes.erase(it); else ++it;
            }
            restore_portable_scene_state(scene,saved.scenes[bank],image_owners,bank_bindings,limits.scene);
            reconnect_runtime_slot_scene_sources(scene,saved.views.ordinary.scene_sources[bank],bank_bindings,source_owners);
            auto& tree=bank?next->layers:next->current_layers;
            auto tree_value=saved.layer_trees[bank];tree_value.allocation_high_water=std::max(tree_value.allocation_high_water,fresh);
            auto tree_import=prepare_portable_layer_tree_import(tree,tree_value,node_bindings,limits.layer_tree);
            if(!commit_portable_layer_tree_import(tree,std::move(tree_import)))
                throw std::logic_error("isolated slot layer tree publication failed");
            auto& states=bank?next->pending_layer_interactions:next->layer_interactions;
            for(const auto& item:saved.extras.interactions[bank]) {
                const auto& i=item.second;
                states.emplace(node_bindings.nodes.at(item.first),LayerInteraction{i.threshold,i.color_multiply,
                    i.drag_area,i.surface_width,i.surface_height,i.filled_alpha,
                    saved.extras.layer_fade_alpha.count(item.first) ? saved.extras.layer_fade_alpha.at(item.first) : 1.f,
                    i.transform,{}});
            }
            LayerEventRegistrySnapshot events;
            for(const auto& item:saved.extras.layer_events[bank]) {
                LayerEventNodeState state;state.enabled=item.second.enabled;state.draggable=item.second.draggable;
                for(unsigned n=0;n<6;++n)state.callback_present[n]=bool(item.second.callbacks[n]);
                events.nodes.push_back({node_bindings.nodes.at(item.first),item.second.callbacks,state});
            }
            std::sort(events.nodes.begin(),events.nodes.end(),[](const auto& a,const auto& b){return a.node<b.node;});
            (bank?next->pending_layer_events:next->native_layer_events).restore_snapshot(events);
        }
        if (!next->buffered_layers()) next->layers.swap(next->current_layers);
        PortableScriptBindings script_bindings;
        for(const auto& program:saved.programs) {
            next->script.register_program(program.registry_name,program.blocks,program.labels);
            script_bindings.programs.emplace(program.id,program.registry_name);
        }
        const auto bind_wait=[&](const PortableScriptFrame& frame) {
            if(frame.sound_wait)script_bindings.sounds.emplace(frame.sound_wait->instance,
                PortableScriptSoundBinding{frame.sound_wait->name,sound_bindings.at(frame.sound_wait->instance)});
        };
        bind_wait(saved.script.live);for(const auto& caller:saved.script.callers)bind_wait(caller);
        auto state=saved.script;
        const auto current=variables.snapshot();
        for(const auto& item:current.entries) if(variable_state_preserves(item.first))
            state.variables.entries.insert_or_assign(item.first,item.second);

        auto& extra=saved.extras;
        for(const auto& item:extra.message_roots)
            next->message_roots.emplace(node_bindings.nodes.at(item.first),text_bindings.at(item.second));
        for(const auto& item:extra.message_presentations)
            next->message_presentations.emplace(text_bindings.at(item.first),MessagePresentation{item.second.properties,item.second.transform});
        for(const auto id:extra.forked_layer_states)next->forked_layer_states.insert(node_bindings.nodes.at(id));
        next->rebuild_ordinary_property_bindings();
        if(!extra.actual_group_memberships.empty()) {
            const auto count=extra.actual_group_memberships.size();
            if(count>credit.available()/sizeof(std::map<SceneNodeId,bool>::value_type))
                throw std::length_error("actual Group recipe map exceeds its isolated preparation credit");
            credit.charge(count*sizeof(std::map<SceneNodeId,bool>::value_type));
            std::map<SceneNodeId,bool> memberships;
            for(const auto& row:extra.actual_group_memberships)memberships.emplace(node_bindings.nodes.at(row.first),row.second);
            next->restore_canonical_slot_groups(memberships,credit.available());
        }
        RuntimeSlotPreparedViewProperties view_properties;
        RuntimeSlotPreparedViewEvents view_events;
        ResidentPreparationReservation property_preparation{credit};
        if(!saved.views.properties.empty() || !saved.views.event_cells.empty()){
            // Factory bounds include its true property/event allocations. The
            // detached singleton Scene projections and catalog maps coexist.
            std::size_t reservation=LayerPropertyOwnerLimits{}.max_metadata_bytes;
            runtime_slot_backlog_add(reservation,saved.views.properties.size(),sizeof(RuntimeSlotPreparedViewProperties::value_type)+4*sizeof(void*));
            runtime_slot_backlog_add(reservation,saved.views.event_cells.size(),sizeof(RuntimeSlotPreparedViewEvents::value_type)+4*sizeof(void*));
            for(const auto& cell:saved.views.properties)if(cell.detached){runtime_slot_backlog_add(reservation,portable_scene_payload_bytes(cell.detached->scene,limits.scene),3);
                runtime_slot_backlog_add(reservation,sizeof(Scene)+sizeof(SceneCheckpointNode)+sizeof(std::vector<SceneNodeId>)+4*sizeof(void*));}
            // Event-only detached latches are outside the property factory.
            for(const auto& cell:saved.views.event_cells){bool property_owned=false;for(const auto& p:saved.views.properties)property_owned|=p.event==cell.id;
                if(!property_owned){runtime_slot_backlog_add(reservation,sizeof(LayerEventHolder)+2*sizeof(LayerEventValue)+16*sizeof(void*));
                    for(const auto& callback:cell.value.callbacks)if(callback){runtime_slot_backlog_add(reservation,sizeof(OwnedLayerListener));runtime_slot_backlog_add(reservation,runtime_slot_backlog_tag_bytes(callback->tag),2);}}}
            property_preparation.reserve(reservation);
        }
        ResidentPreparationReservation ordinary_preparation{credit};
        if(!saved.views.ordinary.owners.empty() || !saved.views.ordinary.property_sources.empty()
            || !saved.views.ordinary.animations.empty() || !saved.views.ordinary.property_animations.empty()){
            std::size_t reservation=0;
            runtime_slot_backlog_add(reservation,saved.views.ordinary.property_sources.size()+saved.views.ordinary.property_animations.size(),sizeof(LayerPropertyWrite));
            runtime_slot_backlog_add(reservation,saved.views.ordinary.animations.size(),sizeof(LayerAnimationState)+2*sizeof(LayerAnimationValue)+16*sizeof(void*));
            for(const auto& anim:saved.views.ordinary.animations)
                runtime_slot_backlog_add(reservation,anim.frames.size(),sizeof(AnimeFrame)+sizeof(std::map<std::uint32_t,std::shared_ptr<const AnimeFrame>>::value_type)+6*sizeof(void*));
            runtime_slot_backlog_add(reservation,saved.views.ordinary.displayed_animations.size(),sizeof(LayerPropertyView));
            runtime_slot_backlog_add(reservation,saved.views.ordinary.intermediate_receivers.size(),
                sizeof(LayerGpuOwner)+2*sizeof(std::shared_ptr<LayerGpuOwner>)+2*sizeof(LayerPropertyValue)
                    +sizeof(LayerEventHolder)+sizeof(LayerEventValue)+32*sizeof(void*));
            runtime_slot_backlog_add(reservation,saved.views.ordinary.owners.size(),
                2*sizeof(LayerGroupOwner)+sizeof(LayerPropertyChild)+4*sizeof(ActualLayerBinding)+sizeof(LayerPropertyBanks)+32*sizeof(void*));
            runtime_slot_backlog_add(reservation,saved.views.ordinary.placements.size()+saved.views.ordinary.tween_targets.size(),sizeof(LayerTweenOwners::value_type)+8*sizeof(void*));
            for(const auto& row:saved.views.ordinary.owners)for(const auto& bank:row.children)for(const auto& child:bank){
                runtime_slot_backlog_add(reservation,2,sizeof(LayerGroupOwner::Children::value_type)+3*sizeof(void*));runtime_slot_backlog_add(reservation,child.first.capacity(),2);}
            for(const auto& cell:saved.views.properties)runtime_slot_backlog_add(reservation,cell.live.size(),sizeof(OrdinarySlotPropertyAliases::value_type)+3*sizeof(void*));
            for(const auto& cell:saved.views.event_cells)runtime_slot_backlog_add(reservation,cell.live.size(),sizeof(OrdinarySlotEventAliases::value_type)+3*sizeof(void*));
            ordinary_preparation.reserve(reservation);
        }
        OrdinarySlotPropertyAliases ordinary_properties;OrdinarySlotEventAliases ordinary_events;
        next->prepare_ordinary_slot_aliases(saved,node_bindings,ordinary_properties,ordinary_events);
        const auto resolve_property_locator=[&](const RuntimeSlotPropertyLocator& where){const auto canonical=ordinary_properties.find({where.node,where.next});if(canonical!=ordinary_properties.end())return canonical->second;const auto id=node_bindings.nodes.at(where.node);const auto found=next->layer_property_banks.find(id);
            if(found==next->layer_property_banks.end())throw std::invalid_argument("resident locator lacks an actual installed property");return where.next?found->second.next_readonly():found->second.current();};
        const auto resolve_event_locator=[&](const RuntimeSlotPropertyLocator& where){const auto canonical=ordinary_events.find({where.node,where.next});if(canonical!=ordinary_events.end())return canonical->second;return (where.next?next->pending_layer_events:next->native_layer_events).holder(node_bindings.nodes.at(where.node));};
        prepare_runtime_slot_property_cells(saved,image_owners,next->layer_property_owners,resolve_property_locator,resolve_event_locator,view_properties,view_events,limits.scene);
        next->restore_ordinary_slot_graph(saved,node_bindings,view_properties,image_owners,source_owners);
        next->hide_drag_latches.reserve(saved.views.temporary_drag.size());
        for(const auto& row:saved.views.temporary_drag){TemporaryDragLatch latch; latch.holder=view_events.at(row.event);latch.original_draggable=row.original_draggable;
            latch.bindings.reserve(row.bindings.size());for(const auto& binding:row.bindings){LayerPropertyView property;
                if(binding.property)property=prepared_runtime_slot_view_property(binding.property,view_properties);
                latch.bindings.push_back({scene_root,binding.next,std::move(property)});}
            next->hide_drag_latches.push_back(std::move(latch));}
        next->check_temporary_drag_latches(next->hide_drag_latches);
        next->layer_publication_pending=extra.layer_publication_pending;
        for(const auto& track:extra.timeline.tracks){const auto capture=[&](PortableSceneNodeId key){const auto id=node_bindings.nodes.at(key);if(!next->layer_tween_owners.count(id))next->layer_tween_owner_key(id,next->layer_tween_owners);};capture(track.target);for(const auto& child:track.children)capture(child.target);}
        next->layer_timeline.prepare_registration_adoption(layer_timeline);
        PortableLayerTimelineImportBindings activity_bindings;
        auto activity_import=prepare_portable_layer_timeline_import(next->layer_timeline,extra.timeline,
            node_bindings,limits.timeline,&activity_bindings);
        for(const auto& track : extra.timeline.tracks) {
            next->layer_tween_targets.insert(node_bindings.nodes.at(track.target));
            for(const auto& child : track.children)next->layer_tween_targets.insert(node_bindings.nodes.at(child.target));
        }
        for(const auto& recovery : extra.layer_tween_recoveries)
            next->layer_tween_continuations.push_back({activity_bindings.continuations.at(recovery.activity),
                activity_bindings.actions.at(recovery.activity),recovery.attempted});
        if(!next->layer_timeline.commit(std::move(activity_import)))
            throw std::logic_error("isolated slot Timeline activity publication failed");
        next->skip=extra.skip;next->automode=extra.automode;next->debug_skip_target=extra.debug_skip_target;
        next->autosave.apply({"autosave",{{"allow",std::to_string(extra.autosave_mode)}},{},-1});
        next->mouse_command.autohide=extra.mouse_autohide;next->click_waiting=extra.click_waiting;
        next->hide_allowed=extra.hide_allowed;next->rclick_allowed=extra.rclick_allowed;
        next->project_message_hide=extra.project_message_hide;next->hide_uses_alpha=extra.hide_uses_alpha;
        next->hide_touch_hold=extra.hide_touch_hold;
        next->exec_menu_transition=extra.exec_menu_transition;next->exec_menu_requested_at=extra.exec_menu_requested_at;
        next->input_controller.set_multi_touch_limit(extra.input_settings.multi_touch_limit);
        next->input_controller.set_use_touch_hold(extra.input_settings.use_touch_hold);
        next->input_controller.set_flick_sensitivity(extra.input_settings.flick_sensitivity);
        next->input_controller.set_ratio(extra.input_transform.ratio);next->input_controller.set_anchor(extra.input_transform.anchor);
        next->key_input.set_touch_keys(extra.touch_keys);
        next->key_configuration.restore_snapshot(extra.key_configuration);next->key_events.restore(extra.key_events);
        next->mode_events.restore_snapshot({extra.mode_events});next->window_events.restore_snapshot({extra.window_default,extra.window_events});
        next->event_handlers=extra.event_handlers;
        // Restore into the isolated candidate without dispatch. Publication does
        // not create a new replay producer: the existing FIFO pump and explicit
        // deferred-restore path consume these exact queues after replacement.
        next->events.restore_state(extra.events);
        next->deferred_layer_events.restore_state(extra.deferred_events);
        for(const auto& item:extra.glyph_configurations){const auto& g=item.second;
            next->glyph_configurations.emplace(item.first,GlyphConfiguration{g.enabled,g.rp_enabled,g.homing,
                g.layer,g.rp_layer,g.left,g.top,g.rp_left,g.rp_top});}
        next->active_glyph=extra.active_glyph;
        for(const auto& file:extra.macro_files)next->macros.add({"macroadd",{{"file",file}},{},-1});
        // Read marks are the current global namespace; a story load does not
        // replace later marks. The captured flag/cache still governs the caret.
        auto marks=read_tracking.snapshot();marks.enabled=extra.read_tracking_enabled;
        marks.last_already_read=extra.last_already_read;next->read_tracking.restore_snapshot(marks);
        next->saved_seplay.restore_snapshot(extra.saved_seplay);
        for(const auto& item:extra.sound_finishes){const auto bytes=slot_tag_bytes(item.second);
            next->sound_finish_events.emplace(sound_bindings.at(item.first),SoundFinishEntry{item.second,bytes});
            next->sound_finish_bytes+=bytes;}
        const auto& history=extra.history;
        next->backlog.restore_snapshot({history.pages,history.write_enabled,history.include_font,history.menu_allowed});
        for (const auto& [name, tags] : history.pending) {
            auto& page = next->pending_history.try_emplace(name).first->second;
            page.tags.assign(tags.begin(), tags.end());
            for (const auto& tag : tags) page.bytes += slot_tag_bytes(tag);
            next->pending_history_bytes += page.bytes;
        }
        next->backlog_message_layer=history.message_layer;next->backlog_layer_name=history.layer_name;
        next->backlog_message_layer_configured=history.message_layer_configured || !history.message_layer.empty();
        for (const auto& [name, layer] : history.icons)
            next->backlog_icons.emplace(name, BowBacklogIcon{true, layer});
        next->backlog_hide_layers = history.hide_layers;
        next->backlog_scroll_options=history.scroll_options;
        next->history_text_template.geometry=history.template_geometry;next->history_text_template.fonts=history.template_fonts;
        if(history.bound_root)next->backlog_bound_root=node_bindings.nodes.at(*history.bound_root);
        next->backlog_directional=saved.views.directional;
        PortableScriptResidentBindings resident_bindings;
        const auto resident_values=runtime_slot_resident_values(saved,limits);
        const auto prepare_backlog=[&](const RuntimeSlotBacklogView& b,const RuntimeSlotTextReference& receiver_ref,
                PortableSceneNodeId root,const RuntimeSlotOverlayPosition* legacy_position,std::uint32_t position_id){
            if(!screen_dimensions)throw std::logic_error("isolated Backlog requires its actual producer/Stage");
            const auto preparation=runtime_slot_backlog_preparation_bound(saved,b,root,legacy_position!=nullptr,view_texts);
            std::size_t reserved=preparation.peak;runtime_slot_backlog_add(reserved,sizeof(BacklogTextActivity)+sizeof(ScriptResidentActivity));
            if(root){runtime_slot_backlog_add(reserved,sizeof(decltype(backlog_roots)::value_type)+4*sizeof(void*));
                runtime_slot_backlog_add(reserved,sizeof(decltype(backlog_root_activities)::value_type)+4*sizeof(void*));}
            for(const auto& m:saved.text.text.messages)if(m.owner==b.source.owner && m.name)runtime_slot_backlog_add(reserved,m.name->capacity());
            resident_preparation.reserve(reserved);
            auto activity=std::make_shared<BacklogTextActivity>();TextOwnerId source_message=0,message=0;
            const auto& source=prepared_runtime_slot_view_text(b.source,view_texts,&source_message);
            const auto& receiver=prepared_runtime_slot_view_text(receiver_ref,view_texts,&message);
            if(source.text!=next->primary_text_owner)throw std::invalid_argument("imported Backlog source is not the actual new primary Text");
            activity->source=source.text;activity->source_message=source_message;activity->receiver=receiver.text;activity->message=message;
            activity->source_preparing=false;
            bool named_source=false;for(const auto& m:saved.text.text.messages)if(m.owner==b.source.owner && m.name){activity->source_name=*m.name;named_source=true;}
            if(!named_source)throw std::invalid_argument("Backlog source has no captured named receiver");
            activity->source_layered=saved.text.layered.at(activity->source_name);
            if(b.source_root)activity->source_root=node_bindings.nodes.at(*b.source_root);
            LayerPropertyView current,pending;
            if(root){
                const auto id=node_bindings.nodes.at(root);activity->root=id;
                auto bank=next->layer_property_banks.find(id);
                if(bank==next->layer_property_banks.end() || !bank->second.current().same_owner(bank->second.next_readonly()))
                    throw std::invalid_argument("Backlog imported rooted cell is absent or forked");
                const auto cell=bank->second.current();bank->second=LayerPropertyBanks(cell,true);current=bank->second.current();pending=bank->second.next_readonly();
            }
            if(!root && position_id){current=prepared_runtime_slot_view_property(position_id,view_properties);pending=current;}
            Impl* const owner=next.get();
            const auto recheck=[owner,activity] {
                if(!owner->restore_preparing)return owner->actual_backlog_receiver_current(*activity);
                if(owner->retired || !owner->layer_property_owners || !activity->receiver
                    || activity->receiver->actual_timeline().property_factory()!=owner->layer_property_owners
                    || activity->receiver->actual_timeline().message_owner(activity->receiver->actual_timeline().selected_message())!=activity->message)
                    return false;
                if(activity->root){const auto bank=owner->layer_property_banks.find(*activity->root);
                    if(bank==owner->layer_property_banks.end() || !bank->second.current_only()
                        || !bank->second.current().same_owner(bank->second.next_readonly())
                        || (!owner->layer_scene.contains(*activity->root) && (!owner->buffered_layers() || !owner->pending_layer_scene.contains(*activity->root))))return false;}
                if(activity->text_template && (!owner->layer_property_owners->owns(activity->text_template->current)
                    || !activity->text_template->current.same_owner(activity->text_template->pending)))return false;
                return true;
            };
            const auto producer=[owner,activity](const BacklogActualTextTemplate& value,const BacklogPage& source,const BacklogPageBuildRequest& request){
                if(!owner->actual_backlog_receiver_current(*activity))throw std::logic_error("imported Backlog lazy producer lost its actual Runtime owner");
                owner->reserve_actual_text_clone_peak(value.shadow);owner->prepare_text_manager_registration();auto row=value.shadow->fork_owner(value.message);owner->register_text_manager_owner(row);
                auto qualified=*activity;qualified.receiver=row;qualified.message=row->actual_timeline().message_owner(row->actual_timeline().selected_message());
                const auto check=[owner,&qualified]{return owner->actual_backlog_receiver_current(qualified);};
                auto page=produce_backlog_actual_row_into(value,row,qualified.message,BacklogActualRowOperation::enter,
                    owner->actual_backlog_recorded_page(source),request,check);owner->admit_actual_text_cohort({value.shadow,row});return page;
            };
            const auto admission=[preparation](const BacklogViewSnapshot& snapshot){
                if(snapshot.pages.capacity()>BacklogStore::maximum_pages
                    || runtime_slot_backlog_snapshot_bytes(snapshot)>preparation.snapshot)
                    throw std::length_error("isolated Backlog actual projection exceeds its precredited capacity bound");
                // True Text containers, images and common property owners have
                // already passed this joint isolated import's admission. Do not
                // allocate another C cohort/inventory graph for a pure refresh.
            };
            const auto prepare_page=[](const BacklogPage& page){return actual_backlog_recorded_page(page);};
            auto prepared=prepare_runtime_slot_backlog_view(b,receiver_ref,root,legacy_position,view_texts,next->layer_property_owners,current,pending,
                producer,admission,BacklogViewLimits{},preparation,recheck,prepare_page);
            activity->text_template=std::const_pointer_cast<BacklogActualTextTemplate>(prepared.text_template);
            if(activity->root){
                const auto expected=backlog_envelope(*prepared.view);
                for(auto* scene:{&next->layer_scene,&next->pending_layer_scene})if(scene->contains(*activity->root)){
                    auto node=scene->node(*activity->root);const auto old=node.logical_envelope;
                    const auto equal=[](const SceneLogicalEnvelopeObject& a,const SceneLogicalEnvelopeObject& b){return a.parent==b.parent && a.width==b.width && a.height==b.height && a.contributes_rectangle==b.contributes_rectangle
                        && a.transform.a==b.transform.a && a.transform.b==b.transform.b && a.transform.c==b.transform.c && a.transform.d==b.transform.d && a.transform.tx==b.transform.tx && a.transform.ty==b.transform.ty;};
                    if(!old || old->kind!=expected->kind || old->objects.size()!=expected->objects.size()
                        || !std::equal(old->objects.begin(),old->objects.end(),expected->objects.begin(),equal))
                        throw std::invalid_argument("rooted Backlog Scene envelope differs from its actual imported row projection");
                    node.logical_envelope=expected;scene->update(*activity->root,std::move(node));
                }
            }
            activity->view=prepared.view;
            if(activity->root){next->backlog_roots.emplace(*activity->root,prepared.view);next->backlog_root_activities.emplace(*activity->root,activity);}
            return std::pair{activity,prepared.view};
        };
        if(saved.views.resident){
            const auto& r=*saved.views.resident;
            if(r.script.kind==ScriptResidentKind::hide){
                TextOwnerId message=0;const auto& receiver=prepared_runtime_slot_view_text(r.receiver,view_texts,&message);
                if(receiver.text!=next->primary_text_owner || r.backlog || r.overlay_position || r.position)throw std::invalid_argument("Hide must bind the true prepared primary Text effect receiver");
                auto activity=std::make_shared<HideTextActivity>();activity->receiver=receiver.text;activity->message=message;activity->page_generation=r.receiver.page_generation;
                if(r.root)activity->root=node_bindings.nodes.at(r.root);
                activity->resident=RuntimeResidentAccess::make(r.script.kind,r.script.previous_status,r.script.entry_clock,r.script.previous_touch_hold);
                next->hide_previous_status=r.script.previous_status;next->project_message_hidden=true;next->hide_text_activity=activity;
                resident_bindings=RuntimeResidentAccess::prepared(activity->resident,r.script.id);
            }else {
            if(!r.backlog)throw std::invalid_argument("Backlog resident has no actual view");
            auto prepared=prepare_backlog(*r.backlog,r.receiver,r.root,r.overlay_position?&*r.overlay_position:nullptr,r.position);
            auto& activity=prepared.first;
            activity->resident=RuntimeResidentAccess::make(r.script.kind,r.script.previous_status,r.script.entry_clock,r.script.previous_touch_hold);
            next->backlog_view=prepared.second;next->backlog_text_activity=activity;next->backlog_menu_owner=activity->source_message;next->backlog_previous_status=r.script.previous_status;
            resident_bindings=RuntimeResidentAccess::prepared(activity->resident,r.script.id);
            }
        }
        for(const auto& attached:saved.views.attached_backlogs){
            auto prepared=prepare_backlog(attached.view,attached.receiver,attached.root,nullptr,0);
            if(saved.extras.history.bound_root==attached.root){next->backlog_view=prepared.second;next->backlog_text_activity=prepared.first;}
        }
        for(const auto& origin:saved.views.history_font_origins){TextOwnerId local=0;const auto& c=prepared_runtime_slot_view_text(origin,view_texts,&local);
            if(origin.container!=1 || c.text!=next->primary_text_owner)throw std::invalid_argument("history font qualification must bind the true new primary container");
            next->history_font_origin_epochs.emplace(local,origin.page_generation);}
        if(!saved.views.outgoing_backlog.empty()) {
            const auto count=saved.views.outgoing_backlog.size();
            if(count>maximum_text_manager_owners || count>credit.available()/sizeof(BacklogOutgoingText))
                throw std::length_error("outgoing Backlog preparation exceeds its owner/peak bounds");
            outgoing_preparation.reserve(count*sizeof(BacklogOutgoingText));
            next->backlog_outgoing_text.reserve(count);
            if(next->backlog_outgoing_text.capacity()>count)
                throw std::length_error("outgoing Backlog descriptor capacity exceeds its reservation");
            for(const auto& outgoing:saved.views.outgoing_backlog) {
                TextOwnerId message=0;
                const auto& receiver=prepared_runtime_slot_view_text(outgoing.receiver,view_texts,&message);
                if(receiver.text==next->primary_text_owner
                    || receiver.text->actual_timeline().property_factory()!=next->layer_property_owners)
                    throw std::invalid_argument("outgoing Backlog import lacks its private actual Text owner");
                const auto& position=prepared_runtime_slot_view_property(outgoing.position,view_properties);
                std::optional<SceneNodeId> root;if(outgoing.root)root=node_bindings.nodes.at(*outgoing.root);
                next->backlog_outgoing_text.push_back({receiver.text,message,root,position});
            }
        }
        restore_portable_script_state(next->script,next->commands,next->variables,state,script_bindings,resident_values,resident_bindings,limits.script.state);
        next->script.prepare_registry_adoption(script);next->variables.inherit_global_dirty(variables);
        next->random_generator=prepare_portable_random_state(saved.random,limits.random.state);
        next->script_now=static_cast<std::uint32_t>(saved.header.logical_time_us/1000);
        next->script_clock_recorded=extra.runtime_clock_recorded;
        next->slot_capture_sequence=std::max(slot_capture_sequence,saved.header.capture_point);
        next->apply_audio_system_variables();
        next->slot_input_baseline=host->input();
        next->slot_input_baseline.touches.clear();next->slot_input_baseline.touch_count=0;
        for(auto& key:next->slot_input_baseline.keys){const auto down=key.second.down;key.second={};key.second.down=down;}
        next->slot_input_baseline_active=true;
        // All owning preparation above stayed inside the charged reservation.
        // Subtract only that reservation (not a checkpoint: nested charges stay)
        // and replace it with the existing exact persistent owner ledger once.
        resident_preparation.release();outgoing_preparation.release();
        property_preparation.release();ordinary_preparation.release();
        // The new actual factory, bindings and activity owners coexist with the
        // old generation until publication. Charge real declared capacities.
        credit.charge(next->layer_property_owners->stats().total_metadata_bytes);
        credit.charge(actual_registry_bytes(next->layer_property_banks));
        credit.charge(next->actual_owner_storage_bytes(false)); // Full Timeline (including Reports) is charged below.
        credit.charge(next->retired_layer_property_edits.capacity()*sizeof(LayerPropertyEdit));
        credit.charge(next->retired_layer_property_views.capacity()*sizeof(LayerPropertyView));
        credit.charge(next->retired_frame_event_edits.capacity()*sizeof(LayerEventEdit));
        credit.charge(next->retired_animation_edits.capacity()*sizeof(LayerAnimationEdit));
        credit.charge(next->displayed_animation_properties.capacity()*sizeof(LayerPropertyView));
        credit.charge(next->native_layer_events.metadata_bytes());
        credit.charge(next->pending_layer_events.metadata_bytes());
        credit.charge(next->layer_timeline.metadata_bytes());
        credit.charge(next->layer_tween_continuations.capacity()*sizeof(LayerTweenRecovery));
        credit.charge(next->audio.fades()->metadata_bytes());
        credit.charge(next->events.retained_bytes());
        credit.charge(next->deferred_layer_events.retained_bytes());
        next->charge_slot_temporary_drag_storage(credit);
        next->charge_slot_resident_view_storage(credit);
        return next;
    }
    void charge_slot_resident_view_storage(SlotPreparationCredit& credit) const {
        // Factory already owns position cells, event values and their resources.
        credit.charge(text_manager_owners.capacity()*sizeof(std::weak_ptr<TextLayers>));
        credit.charge(backlog_outgoing_text.capacity()*sizeof(BacklogOutgoingText));
        credit.charge(history_font_origin_epochs.size()*sizeof(decltype(history_font_origin_epochs)::value_type));
        for(const auto& bank:backlog_directional)credit.charge(bank.capacity()*sizeof(TextAlphaTween));
        if(hide_text_activity){credit.charge(sizeof(HideTextActivity));if(hide_text_activity->resident)credit.charge(sizeof(ScriptResidentActivity));}
        credit.charge(backlog_roots.size()*(sizeof(decltype(backlog_roots)::value_type)+4*sizeof(void*)));
        credit.charge(backlog_root_activities.size()*(sizeof(decltype(backlog_root_activities)::value_type)+4*sizeof(void*)));
        std::set<const BacklogTextActivity*> activities;std::set<const ScriptResidentActivity*> residents;
        const auto activity_storage=[&](const std::shared_ptr<BacklogTextActivity>& activity){
            if(activity && activities.insert(activity.get()).second){credit.charge(sizeof(BacklogTextActivity));credit.charge(activity->source_name.capacity());
                if(activity->resident && residents.insert(activity->resident.get()).second)credit.charge(sizeof(ScriptResidentActivity));}
        };
        activity_storage(backlog_text_activity);activity_storage(backlog_preparing_activity);
        for(const auto& entry:backlog_root_activities)activity_storage(entry.second);
        const auto checked_inventory=[&](const std::shared_ptr<TextLayers>& owner) {
            const auto bound=owner->retained_inventory_bound();
            if(bound.transient_metadata_upper_bound>credit.available())throw std::length_error("slot actual Text inventory preflight exceeds joint peak credit");
            auto actual=owner->retained_inventory();
            if(actual.transient_metadata_bytes>bound.transient_metadata_upper_bound || actual.transient_metadata_bytes>credit.available())throw std::length_error("slot actual Text inventory capacity differs from preflight");
            return actual;
        };
        const auto primary=checked_inventory(primary_text_owner);
        if(primary.unobserved_children)throw std::logic_error("joint slot cannot charge an unobserved Text child graph");
        const auto cohort=capture_text_manager_cohort();
        bool has_secondary_cohort = false;
        for(const auto& owner:cohort)if(owner.get()!=primary_text_owner.get()){ has_secondary_cohort = true; break; }
        if (has_secondary_cohort) {
            PortableImageCapture images;
            // These existing pixels/primary Text bytes were charged by the common
            // old owner path; seed identity only, then charge each additional actual
            // container's metadata and previously unseen immutable image once.
            const auto seed_scene=[&](const Scene& scene){scene.visit_owned_nodes([&](SceneNodeId,const SceneNode& node){
                if(node.source_owner){if(node.source_owner->editing())throw std::logic_error("slot inventory encountered unfinished Source editing");images.add(node.source_owner->sample().rgba);}
                else if(node.image)images.add(node.image);
            });};
            seed_scene(layer_scene);seed_scene(pending_layer_scene);
            for(const auto& image:primary.images)images.add(image);
            auto image_bytes=portable_image_payload_bytes(images.images());
            for(const auto& owner:cohort)if(owner.get()!=primary_text_owner.get()){
                const auto inventory=checked_inventory(owner);if(inventory.unobserved_children)throw std::logic_error("joint slot cannot charge an unobserved retained Text child graph");
                credit.charge(inventory.metadata_payload_bytes);for(const auto& image:inventory.images)images.add(image);}
            const auto all=portable_image_payload_bytes(images.images());credit.charge(all-image_bytes);
        } else {
            const auto check_scene=[&](const Scene& scene){scene.visit_owned_nodes([&](SceneNodeId,const SceneNode& node){
                if(node.source_owner && node.source_owner->editing())throw std::logic_error("slot inventory encountered unfinished Source editing");
            });};
            check_scene(layer_scene);check_scene(pending_layer_scene);
        }
        std::set<const BacklogActualTextTemplate*> templates;
        const auto text_template=[&](const std::shared_ptr<const BacklogActualTextTemplate>& value){if(value && templates.insert(value.get()).second){credit.charge(sizeof(BacklogActualTextTemplate));for(const auto& bank:value->directional)credit.charge(bank.capacity()*sizeof(TextAlphaTween));}};
        if(backlog_text_activity)text_template(backlog_text_activity->text_template);
        if(backlog_preparing_activity)text_template(backlog_preparing_activity->text_template);
        std::set<const BacklogView*> views;const auto view=[&](const std::shared_ptr<BacklogView>& value){if(value && views.insert(value.get()).second){credit.charge(value->retained_metadata_bytes());text_template(value->actual_template());}};
        view(backlog_view);view(backlog_preparing_view);for(const auto& root:backlog_roots)view(root.second);
    }
    void charge_slot_temporary_drag_storage(SlotPreparationCredit& credit) const {
        const auto capacity = [&](std::size_t count, std::size_t width) {
            if (count > credit.available() / width)
                throw std::length_error("joint slot temporary drag storage exceeds preparation credit");
            credit.charge(count * width);
        };
        capacity(hide_drag_latches.capacity(),sizeof(TemporaryDragLatch));
        capacity(retired_hide_drag_latches.capacity(),sizeof(TemporaryDragLatch));
        check_temporary_drag_latches(hide_drag_latches);
        check_temporary_drag_latches(retired_hide_drag_latches);
        std::array<const LayerEventHolder*,maximum_temporary_drag_cells> cells{};
        std::array<bool,maximum_temporary_drag_cells> property_accounted{};
        std::size_t cell_count = 0;
        const auto collect = [&](const auto& latches) {
            for (const auto& latch : latches) {
                capacity(latch.bindings.capacity(),sizeof(TemporaryDragBinding));
                auto index = std::size_t{0};
                while (index < cell_count && !cells[index]->same_owner(*latch.holder)) ++index;
                if (index == cell_count) {
                    if (cell_count == maximum_temporary_drag_cells)
                        throw std::length_error("joint slot temporary drag cells exceed their existing bound");
                    cells[cell_count++] = latch.holder.get();
                }
                for (const auto& binding : latch.bindings)
                    property_accounted[index] = property_accounted[index] || binding.property.valid();
            }
        };
        collect(hide_drag_latches); collect(retired_hide_drag_latches);
        // Real property leases remain in factory stats after node removal. The
        // registry metadata charged below excludes holder values/captures, so
        // charge any other retained actual cell once, including held-only cells.
        for (std::size_t i = 0; i < cell_count; ++i)
            if (!property_accounted[i]) credit.charge(cells[i]->payload_bytes(
                std::min(credit.available(),LayerEventHolder::maximum_payload_bytes)));
    }
    std::size_t slot_retained_bytes(std::size_t maximum = 0) const {
        const auto limit = maximum ? maximum : (slot_options ? slot_options->preparation_bytes
                                                           : RuntimeSlotOptions{}.preparation_bytes);
        SlotPreparationCredit credit{limit};
        if (retained_screenshot) credit.charge(retained_screenshot->byte_capacity());
        credit.charge(audio.preparation_budget().resident_pcm_bytes);
        credit.charge(audio.fades()->metadata_bytes());
        credit.charge(events.retained_bytes());
        credit.charge(deferred_layer_events.retained_bytes());
        // Property cells may outlive Scene/name bindings through held views.
        // This includes each unique event holder and its prepared/retired values.
        credit.charge(layer_property_owners->stats().total_metadata_bytes);
        charge_slot_temporary_drag_storage(credit);
        credit.charge(actual_registry_bytes(layer_property_banks));
        credit.charge(actual_owner_storage_bytes(false)); // Full Timeline (including Reports) is charged below.
        credit.charge(retired_layer_property_edits.capacity()*sizeof(LayerPropertyEdit));
        credit.charge(retired_layer_property_views.capacity()*sizeof(LayerPropertyView));
        credit.charge(retired_frame_event_edits.capacity()*sizeof(LayerEventEdit));
        credit.charge(retired_animation_edits.capacity()*sizeof(LayerAnimationEdit));
        credit.charge(displayed_animation_properties.capacity()*sizeof(LayerPropertyView));
        credit.charge(layer_timeline.metadata_bytes());
        credit.charge(layer_tween_continuations.capacity()*sizeof(LayerTweenRecovery));
        // Recovery records lease the Timeline's same immutable action owner.
        // Its payload is already charged by Timeline metadata, never again here.
        credit.charge(native_layer_events.metadata_bytes());
        credit.charge(pending_layer_events.metadata_bytes());
        credit.charge(retired_event_publication_bytes);
        credit.charge(retired_event_publications.capacity() * sizeof(LayerEventRegistryEdit));
        // Check each bounded owning snapshot before its metadata copy, and
        // add each independent owner with checked aggregate arithmetic.
        credit.charge(layer_scene.export_checkpoint(std::min(credit.available(),Scene::maximum_checkpoint_bytes)).payload_bytes);
        credit.charge(pending_layer_scene.export_checkpoint(std::min(credit.available(),Scene::maximum_checkpoint_bytes)).payload_bytes);
        credit.charge(text_layers.actual_timeline().stats().payload_bytes);
        charge_slot_resident_view_storage(credit);
        credit.charge(font_cache.stats().rgba_bytes);
        if(surfaces)charge_slot_surface(credit,*surfaces);
        if(current_raster_cache)credit.charge(current_raster_cache->stats().pixel_bytes);
        if(next_raster_cache)credit.charge(next_raster_cache->stats().pixel_bytes);
#ifdef SELENIS_FREETYPE
        if(resource_fonts){const auto f=resource_fonts->stats();credit.charge(f.font_bytes);credit.charge(f.rgba_bytes);}
#endif
        return credit.charged;
    }
    static BowTextTweenSnapshot to_bows_text_tween(const TextAlphaTween& spec) {
        BowTextTweenSnapshot value;
        switch (spec.property) {
        case TextTweenProperty::left: value.property = 0; break;
        case TextTweenProperty::top: value.property = 1; break;
        case TextTweenProperty::alpha: value.property = 2; break;
        case TextTweenProperty::scale_x: value.property = 3; break;
        case TextTweenProperty::scale_y: value.property = 4; break;
        case TextTweenProperty::rotate: value.property = 5; break;
        }
        value.entire = spec.entire_block;
        value.ease = static_cast<std::int32_t>(spec.ease);
        value.delta = static_cast<float>(spec.delta);
        value.duration = spec.duration;
        value.delay = spec.glyph_delay;
        value.random_delay = spec.random_delay;
        value.repeat = spec.yoyo;
        value.to_offset = spec.direction == TextAlphaDirection::to_offset;
        return value;
    }

    static TextAlphaTween from_bows_text_tween(const BowTextTweenSnapshot& value) {
        TextAlphaTween spec;
        switch (value.property) {
        case 0: spec.property = TextTweenProperty::left; break;
        case 1: spec.property = TextTweenProperty::top; break;
        case 2: spec.property = TextTweenProperty::alpha; break;
        case 3: spec.property = TextTweenProperty::scale_x; break;
        case 4: spec.property = TextTweenProperty::scale_y; break;
        case 5: spec.property = TextTweenProperty::rotate; break;
        default: throw std::invalid_argument("unsupported BOWS text tween property");
        }
        spec.entire_block = value.entire;
        spec.ease = static_cast<TextTweenEase>(value.ease);
        spec.delta = value.delta;
        spec.duration = value.duration;
        spec.glyph_delay = value.delay;
        spec.random_delay = value.random_delay;
        spec.yoyo = value.repeat;
        spec.direction = value.to_offset ? TextAlphaDirection::to_offset : TextAlphaDirection::from_offset;
        spec.observed_float_alpha = true;
        return spec;
    }

    BowFontProperty capture_bows_font(const FontStyle& style) const {
        if (style.layout.ruby_size || !text_layers.continuous_layout_enabled())
            return native_bow_font(style);
        // Continuous layout reserves zero ruby height for an unset ruby size.
        // The wire stores a concrete height, also for fonts which have no ruby.
        auto effective = style;
        effective.layout.ruby_size = 0;
        return native_bow_font(effective);
    }

    BowBacklogData capture_bows_backlog(const BowSaveArchive& archive) const {
        BowBacklogData stored;
        const auto pages = backlog.snapshot_pages();
        BowBacklogData imported;
        if (std::any_of(pages.begin(), pages.end(), [](const auto& page) { return page.native_bow_page_index.has_value(); })) {
            const auto* section = archive.find_section(31);
            if (!section) throw std::logic_error("backlog page lost its native BOWS origin");
            imported = decode_bow_backlog(*section);
        }
        stored.pages.reserve(pages.size());
        for (const auto& page : pages) {
            if (page.native_bow_page_index) {
                const auto index = *page.native_bow_page_index;
                if (index >= imported.pages.size()) throw std::logic_error("invalid native BOWS backlog origin");
                stored.pages.push_back(std::move(imported.pages[index]));
                continue;
            }
            BowBacklogPage output;
            output.annotation = page.annotation;
            output.blocks = page.tags;
            if (page.logical_bounds) {
                output.rectangle[2] = static_cast<float>(page.logical_bounds->width - 1);
                output.rectangle[3] = static_cast<float>(page.logical_bounds->height - 1);
            }
            const auto& fonts = page.native_fonts ? *page.native_fonts : page.start_fonts;
            output.fonts.reserve(fonts.size());
            for (const auto& style : fonts) output.fonts.push_back(capture_bows_font(style));
            stored.pages.push_back(std::move(output));
        }
        for (std::size_t kind = 0; kind < backlog_directional.size(); ++kind)
            for (const auto& spec : backlog_directional[kind])
                stored.directional[kind].push_back(to_bows_text_tween(spec));
        return stored;
    }

    std::string encode_native_bows_slot(const RuntimeSlotOptions& options) {
        BowSaveArchive archive = loaded_bows_archive ? *loaded_bows_archive : make_default_bows_archive();
        archive.set_section(encode_bow_u8_section(1, automode.allow));
        archive.set_section(encode_bow_u8_section(2, skip.allow));
        archive.set_section(encode_bow_i32_section(5, autosave.mode()));
        archive.set_section(encode_bow_u8_section(6, rclick_allowed));
        archive.set_section(encode_bow_i32_section(9, debug_command.mode));
        archive.set_section(encode_bow_u8_section(15, hide_allowed));
        archive.set_section(encode_bow_u8_section(17, backlog.menu_allowed()));
        archive.set_section(encode_bow_backlog(capture_bows_backlog(archive)));
        archive.set_section(encode_bow_backlog_icons(backlog_icons));
        archive.set_section(encode_bow_string_vec_section(37, backlog_hide_layers));
        archive.set_section(encode_bow_string_section(62, backlog_message_layer));
        archive.set_section(encode_bow_string_vec_section(35, automode.sync_se_names));
        archive.set_section(encode_bow_i32_section(39, debug_command.level));
        archive.set_section(encode_bow_u8_section(52, backlog.write_enabled()));
        archive.set_section(encode_bow_u8_section(57, automode.stop_by_click));
        archive.set_section(encode_bow_u8_section(58, automode.stop_by_stop));
        archive.set_section(encode_bow_u8_section(61, backlog.include_font()));
        archive.set_section(encode_bow_u8_section(68, skip.unread));
        archive.set_section(encode_bow_u8_section(71, read_tracking.enabled()));
        archive.set_section(encode_bow_u8_section(72, automode.active));
        archive.set_section(encode_bow_u8_section(73, skip.command_skip));
        archive.set_section(encode_bow_u8_section(74, skip.control_skip));
        archive.set_section(encode_bow_string_section(81, avoid.configuration().file));
        archive.set_section(encode_bow_i32_section(82, avoid.configuration().windowbutton));
        const auto script_state = export_portable_script_state(
            script, commands, variables, options.limits.script.state);
        const auto to_bow_caret = [&](const PortableScriptFrame& f) {
            BowCaretSnapshot caret;
            caret.field1 = f.status;
            caret.already_read = 0;
            caret.path = (f.program && f.program <= script_state.programs.size())
                ? script_state.programs[f.program - 1].source_name
                : std::string{};
            caret.block_index = static_cast<std::int32_t>(f.index);
            caret.macro_blocks = f.commands;
            caret.macro_block_index = f.commands.empty() ? -1 : 0;
            return caret;
        };
        archive.set_section(encode_bow_caret_section(3, to_bow_caret(script_state.live)));
        std::vector<BowCaretSnapshot> caller_carets;
        caller_carets.reserve(script_state.callers.size());
        for (const auto& c : script_state.callers) {
            caller_carets.push_back(to_bow_caret(c));
        }
        archive.set_section(encode_bow_caret_vec_section(4, caller_carets));

        BowVariablesSnapshot bow_vars;
        for (const auto& [k, v] : script_state.variables.entries) {
            if (variable_state_exports(k) && k.compare(0, 4, "ini.") != 0) {
                bow_vars.variables.emplace_back(k, script_value_text(v));
            }
        }
        for (const auto& local : script_state.variables.locals) {
            std::array<std::vector<std::pair<std::string, std::string>>, 3> scope_arr;
            for (const auto& [k, v] : local.entries) {
                scope_arr[0].emplace_back(k, script_value_text(v));
            }
            bow_vars.local_scopes.push_back(std::move(scope_arr));
        }
        archive.set_section(encode_bow_variables_section(30, bow_vars));
        archive.set_section(encode_bow_string_vec_section(36, macros.files()));
        const auto text_snapshot = text_layers.snapshot();
        const auto* defaults = archive.find_section(63);
        if (!defaults || project_native_bow_font(decode_bow_font_defaults(*defaults)))
            archive.set_section(encode_bow_font_defaults(capture_bows_font(text_snapshot.fonts.defaults())));
        BowFontTable fonts;
        if (const auto* section = archive.find_section(25)) {
            for (auto& [name, stack] : decode_bow_message_fonts(*section)) {
                if (std::any_of(stack.begin(), stack.end(), [](const auto& item) {
                        return !project_native_bow_font(item);
                    })) fonts.emplace(name, std::move(stack));
            }
        }
        for (const auto& [name, stacks] : text_snapshot.fonts.export_portable_state().messages) {
            if (fonts.count(name)) continue;
            auto& out = fonts[name];
            out.reserve(stacks.page_start.size());
            for (const auto& style : stacks.page_start) out.push_back(capture_bows_font(style));
        }
        archive.set_section(encode_bow_message_fonts(fonts));
        archive.set_section(encode_bow_string_section(11, text_snapshot.text.selected));
        archive.set_section(encode_bow_string_vec_section(12, text_snapshot.stack));
        std::vector<std::string> layered_names;
        for (const auto& [name, layered] : text_snapshot.layered)
            if (layered) layered_names.push_back(name);
        archive.set_section(encode_bow_string_vec_section(64, layered_names));
        constexpr std::array<std::uint32_t, 4> tween_tags{13, 14, 59, 60};
        for (std::size_t kind = 0; kind < tween_tags.size(); ++kind) {
            BowTextTweenMap bank;
            for (const auto& [name, flags] : text_snapshot.tween_bank_presence) {
                if (!flags[kind]) continue;
                const auto found = text_snapshot.tween_configuration.find(name);
                if (found == text_snapshot.tween_configuration.end())
                    throw std::logic_error("text tween presence has no owning bank");
                auto& output = bank[name];
                for (const auto& spec : found->second[kind]) {
                    output.push_back(to_bows_text_tween(spec));
                }
            }
            archive.set_section(encode_bow_text_tween_map_section(tween_tags[kind], bank));
        }

        std::map<std::string, BowGlyphSnapshot> bow_glyphs;
        for (const auto& [msg_id, cfg] : glyph_configurations) {
            BowGlyphSnapshot snap;
            snap.enabled = cfg.enabled;
            snap.rp_enabled = cfg.rp_enabled;
            snap.homing = cfg.homing;
            snap.layer = cfg.layer;
            snap.rp_layer = cfg.rp_layer;
            snap.left = cfg.left;
            snap.top = cfg.top;
            snap.rp_left = cfg.rp_left;
            snap.rp_top = cfg.rp_top;
            bow_glyphs.emplace(msg_id, std::move(snap));
        }
        archive.set_section(encode_bow_glyph_map_section(18, bow_glyphs));

        std::map<std::string, std::vector<ScriptTag>> text_history;
        for (const auto& [name, page] : pending_history) text_history.emplace(name, page.capture());
        archive.set_section(encode_bow_map_string_block_vec_section(24, text_history));
        archive.set_section(encode_bow_map_string_block_section(66, bows_page_prohibit));
        archive.set_section(encode_bow_map_string_block_section(67, bows_current_prohibit));
        archive.set_section(encode_bow_map_string_block_section(75, bows_page_indent));
        archive.set_section(encode_bow_map_string_block_section(76, bows_current_indent));
        archive.set_section(encode_bow_map_string_block_vec_section(26, bows_stage_layers));
        const auto se_snap = saved_seplay.snapshot();
        std::map<std::string, ScriptTag> seplay_map(se_snap.begin(), se_snap.end());
        archive.set_section(encode_bow_map_string_block_section(53, seplay_map));
        // Rev3294 CSaveData::Serialize 0x76abd8 and 0x76ac00.
        archive.set_section(encode_bow_u8_section(28, saved_default_sound.has_value()));
        if (saved_default_sound) archive.set_section(encode_bow_block_section(29, *saved_default_sound));
        else archive.sections.erase(std::remove_if(archive.sections.begin(), archive.sections.end(),
            [](const BowSaveSection& section) { return section.tag == 29; }), archive.sections.end());

        archive.set_section(encode_bow_string_section(34, event_handlers[0]));
        archive.set_section(encode_bow_string_section(38, event_handlers[1]));
        archive.set_section(encode_bow_string_section(50, event_handlers[2]));
        archive.set_section(encode_bow_string_section(69, event_handlers[4]));
        archive.set_section(encode_bow_string_section(70, event_handlers[5]));
        archive.set_section(encode_bow_string_section(80, event_handlers[3]));
        archive.set_section(encode_bow_string_section(84, event_handlers[6]));
        const auto modes = mode_events.snapshot();
        for (std::size_t i = 0; i < modes.blocks.size(); ++i)
            archive.set_section(encode_bow_block_section(static_cast<std::uint32_t>(40 + i),
                modes.blocks[i].value_or(ScriptTag{})));
        const auto windows = window_events.snapshot();
        archive.set_section(encode_bow_block_section(77, windows.default_block.value_or(ScriptTag{})));
        archive.set_section(encode_bow_map_i32_block_section(83, windows.keyed));
        const auto ke_snap = key_events.snapshot();
        archive.set_section(encode_bow_map_i32_block_section(56, ke_snap.decide));
        archive.set_section(encode_bow_map_i32_block_section(78, ke_snap.push));
        archive.set_section(encode_bow_key_config_section(65, key_configuration.snapshot()));
        return encode_bow_archive(archive);
    }
    void clear_unprotected_bows_stage_layers() {
        std::set<SceneNodeId> protected_nodes;
        for (const auto& [node_id, _] : message_roots) protected_nodes.insert(node_id);
        for (const auto& [node_id, _] : backlog_roots) protected_nodes.insert(node_id);
        const auto has_protected_descendant = [&](auto& self, SceneNodeId node_id) -> bool {
            if (protected_nodes.count(node_id)) return true;
            for (const auto& child : layers.children(node_id)) {
                if (self(self, child.id)) return true;
            }
            return false;
        };
        std::vector<std::string> to_delete;
        const auto collect = [&](auto& self, SceneNodeId parent_id) -> void {
            for (const auto& child : layers.children(parent_id)) {
                if (protected_nodes.count(child.id)) continue;
                if (has_protected_descendant(has_protected_descendant, child.id)) {
                    self(self, child.id);
                } else {
                    to_delete.push_back(child.name);
                }
            }
        };
        collect(collect, scene_root);
        for (const auto& full : to_delete) {
            const ScriptTag command{"lydel", {{"id", full}}, {}, -1};
            try { edit_ordinary_layer(command); }
            catch (const std::length_error&) { throw; }
            catch (const std::bad_alloc&) { throw; }
            catch (const std::exception& error) {
                observe_runtime_diagnostic("bows_replay_failed", full,
                    std::string("BOWS replay lydel: ") + error.what(), command);
            }
        }
    }
    void validate_bows_draw_programs() const {
        const auto& states = buffered_layers() ? pending_layer_interactions : layer_interactions;
        for (const auto& [_, state] : states) {
            const auto& name = state.shader.read().shader;
            if (!name.empty() && !layer_shaders.find(name))
                throw std::runtime_error("BOWS load requires registered layer shader: " + name);
        }
    }
    struct BowsLoadRollback {
        Impl& live;
        ScriptScheduler script = live.script;
        CommandQueue commands = live.commands;
        VariableStore variables = live.variables;
        ReadTracking reads = live.read_tracking;
        MacroCommands macros = live.macros;
        decltype(Impl::event_handlers) handlers = live.event_handlers;
        OwnedModeEvents mode_events;
        OwnedWindowEvents window_events;
        KeyConfiguration key_configuration;
        key_events::OwnedKeyEvents key_events;
        EventQueue events;
        DeferredLayerEvents deferred_events = live.deferred_layer_events;
        AutomodeCommandState automode = live.automode;
        SkipCommandState skip = live.skip;
        AutosavePolicy autosave = live.autosave;
        DebugCommandState debug = live.debug_command;
        AvoidConfiguration avoid;
        BacklogStore backlog{live.backlog.limits()};
        BacklogTweenBanks backlog_directional = live.backlog_directional;
        BowBacklogIcons backlog_icons = live.backlog_icons;
        std::vector<std::string> backlog_hide_layers = live.backlog_hide_layers;
        std::string backlog_message_layer = live.backlog_message_layer;
        const bool backlog_message_layer_configured = live.backlog_message_layer_configured;
        const bool rclick = live.rclick_allowed, hide = live.hide_allowed;
        const bool click_waiting = live.click_waiting, pending = live.layer_publication_pending;
        const bool frame_stopped = live.script_frame_stopped;
        const bool exit_requested = live.exit_requested;
        const bool touch_hold = live.input_controller.settings().use_touch_hold;

        SceneRollback current_scene = live.layer_scene.stage_rollback();
        SceneRollback next_scene = live.pending_layer_scene.stage_rollback();
        LayerTree current_layers = live.current_layers, next_layers = live.layers;
        LayerInteractionStates current_states = live.layer_interactions, next_states = live.pending_layer_interactions;
        LayerEventRegistry current_events, next_events;
        LayerInput layer_input{live.layer_scene};
        OrdinaryPropertyBindings bindings = live.layer_property_banks;
        LayerPropertyEdit property_cells = live.layer_property_owners->stage_rollback();
        std::map<std::shared_ptr<LayerEventHolder>, LayerEventEdit> event_cells;
        std::map<std::shared_ptr<LayerGroupOwner>, LayerGroupBindingsEdit> groups;
        std::map<std::shared_ptr<LayerPropertyChild>, LayerPropertyBanks> children;
        std::map<std::shared_ptr<LayerEmoteOwner>, LayerPropertyBanks> emote_owners;
        std::map<std::shared_ptr<LayerAnimationState>, LayerAnimationEdit> animations;
        decltype(Impl::forked_layer_states) forks = live.forked_layer_states;
        LayerTimelineUpdate layer_timeline = live.layer_timeline.stage_rollback();
        LayerTimelineUpdate transition_timeline = live.scene_transition_timeline.stage_rollback();
        decltype(Impl::layer_tween_targets) tween_targets = live.layer_tween_targets;
        decltype(Impl::layer_tween_owners) tween_owners = live.layer_tween_owners;
        decltype(Impl::layer_tween_continuations) tween_continuations = live.layer_tween_continuations;
        decltype(Impl::displayed_animation_properties) displayed_animations = live.displayed_animation_properties;
        decltype(Impl::video_layers) video_layers = live.video_layers;
        decltype(Impl::sliders) sliders = live.sliders;
        decltype(Impl::backlog_roots) backlog_roots = live.backlog_roots;
        decltype(Impl::backlog_root_activities) backlog_activities = live.backlog_root_activities;
        decltype(Impl::backlog_view) backlog_view = live.backlog_view;
        decltype(Impl::backlog_text_activity) backlog_activity = live.backlog_text_activity;
        decltype(Impl::backlog_bound_root) backlog_root = live.backlog_bound_root;
        decltype(Impl::message_roots) message_roots = live.message_roots;
        decltype(Impl::message_presentations) message_presentations = live.message_presentations;
        TextLayersRollback text = live.text_layers.stage_rollback();
        decltype(Impl::glyph_configurations) glyphs = live.glyph_configurations;
        std::string active_glyph = live.active_glyph;
        bool glyph_homing = live.active_glyph_homing;
        decltype(Impl::homing_glyph) homing_glyph = live.homing_glyph;
        decltype(Impl::pending_history) pending_history = live.pending_history;
        std::size_t pending_history_bytes = live.pending_history_bytes;
        decltype(Impl::history_font_origin_epochs) history_fonts = live.history_font_origin_epochs;
        decltype(Impl::bows_page_prohibit) page_prohibit = live.bows_page_prohibit, current_prohibit = live.bows_current_prohibit;
        decltype(Impl::bows_page_indent) page_indent = live.bows_page_indent, current_indent = live.bows_current_indent;
        decltype(Impl::loaded_bows_archive) archive = live.loaded_bows_archive;
        decltype(Impl::bows_stage_layers) stage = live.bows_stage_layers;
        LayerShaderRegistry shaders{live.resources};
        MagicPaths paths = live.magic_paths;
        RandomGenerator random = live.random_generator;
        int lua_filters[3] = {live.tag_filter, live.event_filter, live.log_filter};
        bool lua_filters_held = false;
        LuaLoadCheckpoint lua;

        AudioService audio{live.audio_limits};
        SavedSeCommands se;
        decltype(Impl::saved_default_sound) default_sound = live.saved_default_sound;
        decltype(Impl::sound_finish_events) sound_events = live.sound_finish_events;
        std::size_t sound_bytes = live.sound_finish_bytes;
        decltype(Impl::sound_completions) sound_completions = live.sound_completions;
        std::size_t sound_index = live.sound_completion_index;
        bool sound_reported = live.sound_completions_reported;
        bool audio_staged = false;
        bool audio_published = false;

        explicit BowsLoadRollback(Impl& owner) : live(owner) {
            mode_events.restore_snapshot(live.mode_events.snapshot());
            window_events.restore_snapshot(live.window_events.snapshot());
            key_configuration.restore_snapshot(live.key_configuration.snapshot());
            key_events.restore(live.key_events.snapshot());
            events.restore_state(live.events.capture_state());
            const auto& config = live.avoid.configuration();
            avoid.configure({"avoid", {{"file", config.file}, {"windowbutton", std::to_string(config.windowbutton)}}, {}, -1});
            backlog.restore_snapshot(live.backlog.snapshot());
            current_events.copy_bindings_for_rollback(live.native_layer_events);
            next_events.copy_bindings_for_rollback(live.pending_layer_events);
            layer_input.copy_bindings_from(live.layer_input);
            shaders.copy_programs_from(live.layer_shaders);
            audio.copy_playback_from(live.audio);
            se.restore_snapshot(live.saved_seplay.snapshot());
            const auto capture_holder = [&](const auto& holder) {
                if (holder && !event_cells.count(holder)) event_cells.emplace(holder, holder->stage_rollback());
            };
            const auto capture_property = [&](const auto& property) {
                if (!property.valid()) return;
                capture_holder(property.event_state());
                const auto animation = property.animation_state();
                if (animation && !animations.count(animation)) animations.emplace(animation, animation->stage_rollback());
            };
            const auto capture_object = [&](auto& self, const std::shared_ptr<LayerOwnedChild>& object) -> void {
                if (!object) return;
                capture_property(object->property(false));
                capture_property(object->property(true));
                if (auto group = std::dynamic_pointer_cast<LayerGroupOwner>(object)) {
                    if (groups.count(group)) return;
                    groups.emplace(group, group->stage_rollback());
                    group->for_each_retained_child([&](const auto& child) { self(self, child); });
                } else if (auto child = std::dynamic_pointer_cast<LayerPropertyChild>(object)) {
                    children.try_emplace(child, child->banks());
                } else if (auto emote = std::dynamic_pointer_cast<LayerEmoteOwner>(object)) {
                    emote_owners.try_emplace(emote, emote->stage_rollback());
                }
            };
            for (const auto& pair : bindings) {
                capture_property(pair.second.current());
                capture_property(pair.second.next_readonly());
                if (pair.second.has_actual_owner()) capture_object(capture_object, pair.second.actual_object());
            }
            for (const auto& reference : live.actual_object_credit) capture_object(capture_object, reference.lock());
            for (const auto* scene : {&live.layer_scene, &live.pending_layer_scene}) {
                const auto& registry = scene == &live.layer_scene ? live.native_layer_events : live.pending_layer_events;
                scene->visit_owned_nodes([&](SceneNodeId id, const SceneNode&) { capture_holder(registry.holder(id)); });
            }
        }
        void begin() noexcept {
            live.restoring_bows_transaction = true;
            live.bows_held_lua_filters = lua_filters;
            lua_filters_held = true;
            live.audio.stage_playback(audio);
            audio_staged = true;
        }
        void release_lua_filters(bool restore) noexcept {
            if (!lua_filters_held) return;
            live.bows_held_lua_filters = nullptr;
            int* const slots[] = {&live.tag_filter, &live.event_filter, &live.log_filter};
            for (int index = 0; index < 3; ++index) {
                const auto old = lua_filters[index];
                auto& current = *slots[index];
                if (old == current) continue;
                live.release_lua_reference(live.lua, restore ? current : old);
                if (restore) current = old;
            }
            lua_filters_held = false;
        }
        ~BowsLoadRollback() { release_lua_filters(false); }
        void publish_audio() {
            if (!audio_staged) return;
            live.audio.unstage_playback();
            audio_staged = false;
            live.audio.publish_playback_from(audio);
            audio_published = true;
        }
        void accept() {
            publish_audio();
            release_lua_filters(false);
            lua.release();
            live.restoring_bows_transaction = false;
            live.collect_video();
        }
        void rollback() noexcept {
            lua.rollback();
            release_lua_filters(true);
            if (audio_staged) live.audio.unstage_playback();
            if (audio_published) live.audio.publish_playback_from(audio);
            live.restoring_bows_transaction = false;
            live.modal_dialog.cancel();
            if (live.video) {
                for (const auto& [id, handle] : live.video_layers)
                    if (!video_layers.count(id)) live.video->retire(handle);
            }
            live.scene_transition.reset();
            live.layer_timeline.rollback(std::move(layer_timeline));
            live.scene_transition_timeline.rollback(std::move(transition_timeline));
            for (auto& [owner, value] : animations) owner->rollback(std::move(value));
            for (auto& [owner, value] : groups) owner->rollback(std::move(value));
            for (auto& [owner, value] : children) std::swap(owner->banks(), value);
            for (auto& [owner, value] : emote_owners) owner->rollback(value);
            for (auto& [owner, value] : event_cells) owner->rollback(std::move(value));
            live.layer_property_owners->rollback(std::move(property_cells));
            if (!live.text_layers.rollback(std::move(text))) std::terminate();
            live.layer_scene.rollback(std::move(current_scene));
            live.pending_layer_scene.rollback(std::move(next_scene));
            live.native_layer_events.swap(current_events);
            live.pending_layer_events.swap(next_events);
            live.layer_input.swap_bindings(layer_input);
            live.publish_ordinary_bindings(bindings);
            live.publish_ordinary_forks(forks);
            live.current_layers.swap(current_layers);
            live.layers.swap(next_layers);
            live.layer_interactions.swap(current_states);
            live.pending_layer_interactions.swap(next_states);
            live.layer_tween_targets.swap(tween_targets);
            live.layer_tween_owners.swap(tween_owners);
            live.layer_tween_continuations.swap(tween_continuations);
            live.displayed_animation_properties.swap(displayed_animations);
            live.video_layers.swap(video_layers);
            live.sliders.swap(sliders);
            live.backlog_roots.swap(backlog_roots);
            live.backlog_root_activities.swap(backlog_activities);
            live.backlog_view.swap(backlog_view);
            live.backlog_text_activity.swap(backlog_activity);
            live.backlog_bound_root.swap(backlog_root);
            live.message_roots.swap(message_roots);
            live.message_presentations.swap(message_presentations);
            live.glyph_configurations.swap(glyphs);
            live.active_glyph.swap(active_glyph);
            live.active_glyph_homing = glyph_homing;
            live.homing_glyph.swap(homing_glyph);
            live.pending_history.swap(pending_history);
            live.pending_history_bytes = pending_history_bytes;
            live.history_font_origin_epochs.swap(history_fonts);
            live.bows_page_prohibit.swap(page_prohibit);
            live.bows_current_prohibit.swap(current_prohibit);
            live.bows_page_indent.swap(page_indent);
            live.bows_current_indent.swap(current_indent);
            live.loaded_bows_archive.swap(archive);
            live.bows_stage_layers.swap(stage);
            live.layer_shaders.swap_programs(shaders);
            if (live.current_raster_cache) live.current_raster_cache->clear();
            if (live.next_raster_cache) live.next_raster_cache->clear();
            live.magic_paths.swap(paths);
            live.random_generator = random;
            live.script = std::move(script);
            live.commands = std::move(commands);
            live.variables = std::move(variables);
            live.read_tracking.swap(reads);
            live.macros = std::move(macros);
            live.event_handlers.swap(handlers);
            live.mode_events.swap(mode_events);
            live.window_events.swap(window_events);
            live.key_configuration.swap(key_configuration);
            live.key_events.swap(key_events);
            live.events.swap(events);
            live.deferred_layer_events = std::move(deferred_events);
            live.automode = std::move(automode);
            live.skip = skip;
            live.autosave = autosave;
            live.debug_command = debug;
            live.avoid.swap(avoid);
            live.backlog.swap(backlog);
            live.backlog_directional.swap(backlog_directional);
            live.backlog_icons.swap(backlog_icons);
            live.backlog_hide_layers.swap(backlog_hide_layers);
            live.backlog_message_layer.swap(backlog_message_layer);
            live.backlog_message_layer_configured = backlog_message_layer_configured;
            live.rclick_allowed = rclick;
            live.hide_allowed = hide;
            live.click_waiting = click_waiting;
            live.layer_publication_pending = pending;
            live.input_controller.set_use_touch_hold(touch_hold);
            live.saved_seplay.swap(se);
            live.saved_default_sound.swap(default_sound);
            live.sound_finish_events.swap(sound_events);
            live.sound_finish_bytes = sound_bytes;
            live.sound_completions.swap(sound_completions);
            live.sound_completion_index = sound_index;
            live.sound_completions_reported = sound_reported;
            live.script_frame_stopped = frame_stopped;
            live.exit_requested = exit_requested;
        }
    };
    static std::string_view bows_layer_file(std::string_view file) {
        if (file.empty() || file.front() == ':') return file;
        if (file.front() != '/' && file.front() != '\\' && file.find(':') == file.npos) return file;
        const auto slash = file.find_last_of("/\\");
        const auto base = slash == file.npos ? file : file.substr(slash + 1);
        return base.empty() ? file : base;
    }
    SurfaceCache* predecode_bows_stage_images(const std::map<std::string, std::vector<ScriptTag>>& stage) {
        if (!resources || debug_skip_target) return nullptr;
        try {
            std::vector<std::string> keys;
            for (const auto& [_, commands] : stage) {
                for (const auto& command : commands) {
                    if (command.name != "lyc") continue;
                    for (const auto* field : {"file", "mask"}) {
                        const auto found = command.parameters.find(field);
                        if (found == command.parameters.end() || found->second.empty()) continue;
                        const auto path = std::string_view(field) == "file"
                            ? bows_layer_file(found->second) : std::string_view(found->second);
                        if (auto key = magic_paths.resolve(script_path_utf8(path, command.string_charset)))
                            keys.push_back(std::move(*key));
                    }
                }
            }
            if (keys.size() >= 2) {
                auto& cache = surface_cache();
                if (cache.predecode_images(keys, layer_image_limits)) return &cache;
            }
        } catch (const std::exception&) {
            // Speculation is optional. Ordered replay retains its own errors,
            // resource fallbacks and rollback boundary.
        }
        return nullptr;
    }
    void load_native_bows_slot(std::string_view bytes, std::string_view file, const ScriptTag* command,
                               bool publish_immediately = true) {
        const RuntimeSlotOptions defaults;
        const auto& options = slot_options ? *slot_options : defaults;
        const auto* transition = command && command->parameters.count("type") ? command : nullptr;
        auto archive = decode_bow_archive(bytes, "BOWS");
        const bool has_text_selection = archive.find_section(11) != nullptr;
        const bool has_glyph_bank = archive.find_section(18) != nullptr;
        const auto load_bool = [&](std::uint32_t tag, bool& value) {
            if (const auto* section = archive.find_section(tag)) {
                const auto byte = decode_bow_u8_section(*section);
                if (byte > 1) throw std::invalid_argument("unsupported BOWS boolean value");
                value = byte != 0;
            }
        };
        auto staged_automode = automode;
        auto staged_skip = skip;
        auto staged_autosave = autosave;
        auto staged_debug = debug_command;
        bool staged_rclick = rclick_allowed, staged_hide = hide_allowed;
        bool staged_menu = backlog.menu_allowed(), staged_write = backlog.write_enabled();
        bool staged_font = backlog.include_font(), staged_reads = read_tracking.enabled();
        load_bool(1, staged_automode.allow);
        load_bool(2, staged_skip.allow);
        load_bool(6, staged_rclick);
        load_bool(15, staged_hide);
        load_bool(17, staged_menu);
        load_bool(52, staged_write);
        load_bool(57, staged_automode.stop_by_click);
        load_bool(58, staged_automode.stop_by_stop);
        load_bool(61, staged_font);
        load_bool(68, staged_skip.unread);
        load_bool(71, staged_reads);
        load_bool(72, staged_automode.active);
        load_bool(73, staged_skip.command_skip);
        load_bool(74, staged_skip.control_skip);
        BacklogStore staged_backlog(backlog.limits());
        BacklogTweenBanks staged_backlog_directional;
        bool retained_unprojected_backlog_fonts = false;
        if (const auto* section = archive.find_section(31)) {
            auto wire_history = decode_bow_backlog(*section);
            BacklogSnapshot restored;
            restored.pages.reserve(wire_history.pages.size());
            for (std::uint32_t index = 0; index < wire_history.pages.size(); ++index) {
                auto& page = wire_history.pages[index];
                BacklogPage typed;
                typed.native_bow_page_index = index;
                typed.annotation = std::move(page.annotation);
                typed.tags = std::move(page.blocks);
                for (auto& block : typed.tags) block.string_charset = script_charset;
                const auto& bounds = page.rectangle;
                if (bounds != std::array<float, 4>{}) {
                    const auto width = static_cast<float>(bounds[2] - bounds[0] + 1);
                    const auto height = static_cast<float>(bounds[3] - bounds[1] + 1);
                    typed.logical_bounds = FloatRect{bounds[0], bounds[1], width, height};
                }
                auto& fonts = typed.native_fonts.emplace();
                for (const auto& record : page.fonts) {
                    auto style = project_native_bow_font(record);
                    if (!style) {
                        retained_unprojected_backlog_fonts = true;
                        fonts.clear();
                        break;
                    }
                    fonts.push_back(std::move(*style));
                }
                restored.pages.push_back(std::move(typed));
            }
            for (std::size_t kind = 0; kind < wire_history.directional.size(); ++kind) {
                auto& bank = staged_backlog_directional[kind];
                for (const auto& encoded : wire_history.directional[kind]) {
                    const auto value = from_bows_text_tween(encoded);
                    if (!std::isfinite(value.delta) || std::abs(value.delta) > 1000000
                        || value.duration > INT32_MAX || value.glyph_delay > INT32_MAX
                        || static_cast<std::uint32_t>(value.ease) > 31 || value.yoyo < -1)
                        throw std::invalid_argument("invalid native BOWS backlog tween");
                    bank.push_back(value);
                }
            }
            staged_backlog.restore_snapshot(restored);
        }
        staged_backlog.restore_configuration(staged_write, staged_font, staged_menu);
        const auto* icon_section = archive.find_section(20);
        const auto* hide_section = archive.find_section(37);
        const auto* message_section = archive.find_section(62);
        auto staged_icons = icon_section ? decode_bow_backlog_icons(*icon_section) : BowBacklogIcons{};
        auto staged_hidden = hide_section ? decode_bow_string_vec_section(*hide_section) : std::vector<std::string>{};
        auto staged_backlog_message = message_section ? decode_bow_string_section(*message_section) : std::string{};
        const auto validate_backlog_name = [](std::string_view name) {
            if (name.size() > FontState::maximum_message_bytes || name.find('\0') != name.npos)
                throw std::invalid_argument("invalid native BOWS backlog name");
        };
        validate_backlog_name(staged_backlog_message);
        for (const auto& name : staged_hidden) validate_backlog_name(name);
        std::sort(staged_hidden.begin(), staged_hidden.end());
        staged_hidden.erase(std::unique(staged_hidden.begin(), staged_hidden.end()), staged_hidden.end());
        if (const auto* section = archive.find_section(5)) {
            const auto mode = decode_bow_i32_section(*section);
            // Project policy: AutosavePolicy can represent only modes 0 through 2.
            if (mode < 0 || mode > 2) throw std::invalid_argument("unsupported BOWS autosave policy");
            staged_autosave.apply({"autosave", {{"allow", std::to_string(mode)}}, {}, -1});
        }
        if (const auto* section = archive.find_section(9))
            staged_debug.mode = decode_bow_i32_section(*section);
        if (const auto* section = archive.find_section(39))
            staged_debug.level = decode_bow_i32_section(*section);
        if (const auto* section = archive.find_section(35)) {
            AutomodeCommandRequest request;
            request.sync_se_names = decode_bow_string_vec_section(*section);
            const bool allowed = staged_automode.allow;
            (void)apply_automode_command(staged_automode, std::move(request), {});
            staged_automode.allow = allowed;
        }
        auto avoid_state = avoid.configuration();
        if (const auto* section = archive.find_section(81))
            avoid_state.file = decode_bow_string_section(*section);
        if (const auto* section = archive.find_section(82))
            avoid_state.windowbutton = decode_bow_i32_section(*section);
        AvoidConfiguration staged_avoid;
        staged_avoid.configure({"avoid", {{"file", avoid_state.file},
            {"windowbutton", std::to_string(avoid_state.windowbutton)}}, {}, -1});
        if (!avoid.can_swap(staged_avoid))
            throw std::logic_error("BOWS avoid configuration cannot be published");
        BowCaretSnapshot active_caret;
        if (const auto* sec3 = archive.find_section(3)) {
            active_caret = decode_bow_caret_section(*sec3);
        }
        std::vector<BowCaretSnapshot> caller_carets;
        if (const auto* sec4 = archive.find_section(4)) {
            caller_carets = decode_bow_caret_vec_section(*sec4);
        }
        BowVariablesSnapshot bow_vars;
        if (const auto* sec30 = archive.find_section(30)) {
            bow_vars = decode_bow_variables_section(*sec30);
        }
        std::vector<std::string> macro_files;
        if (const auto* sec36 = archive.find_section(36)) {
            macro_files = decode_bow_string_vec_section(*sec36);
        }
        std::map<std::string, std::vector<ScriptTag>> stage_layers;
        if (const auto* sec26 = archive.find_section(26)) {
            stage_layers = decode_bow_map_string_block_vec_section(*sec26);
        }
        std::optional<ScriptTag> default_sound;
        const auto* sound_block = archive.find_section(29);
        std::optional<ScriptTag> decoded_sound;
        if (sound_block) decoded_sound = decode_bow_block_section(*sound_block);
        if (const auto* active = archive.find_section(28); active && decode_bow_u8_section(*active)) {
            if (!decoded_sound) throw std::invalid_argument("active BOWS default sound has no command");
            default_sound = std::move(decoded_sound);
            if (builtin_command_route(default_sound->name) != "splay" && builtin_command_route(default_sound->name) != "sxfade")
                throw std::invalid_argument("invalid BOWS default sound command");
            (void)sound_play_request(*default_sound, native_command_returns());
        }
        std::map<std::string, ScriptTag> seplays;
        SavedSeCommands staged_seplay;
        if (const auto* sec53 = archive.find_section(53)) {
            seplays = decode_bow_map_string_block_section(*sec53);
            SavedSeCommands::Snapshot saved;
            for (auto& [id, block] : seplays) {
                if (block.name.empty() && block.source.empty() && block.parameters.empty()) {
                    block.line = 0;
                    saved.emplace(id, block);
                } else if (builtin_command_route(block.name) == "seplay") {
                    block.line = -1;
                    (void)sound_play_request(block, native_command_returns(), true);
                    saved.emplace(id, block);
                } else if (block.name == "voice") {
                    // CommandVoice with the native replay flag is inert.
                    saved.emplace(id, block);
                }
            }
            staged_seplay.restore_snapshot(saved);
        }
        std::map<std::string, std::vector<ScriptTag>> text_history;
        if (const auto* sec24 = archive.find_section(24)) {
            text_history = decode_bow_map_string_block_vec_section(*sec24);
        }
        std::map<std::string, ScriptTag> loaded_page_prohibit, loaded_current_prohibit;
        std::map<std::string, ScriptTag> loaded_page_indent, loaded_current_indent;
        if (const auto* sec66 = archive.find_section(66)) {
            loaded_page_prohibit = decode_bow_map_string_block_section(*sec66);
        }
        if (const auto* sec67 = archive.find_section(67)) {
            loaded_current_prohibit = decode_bow_map_string_block_section(*sec67);
        }
        if (const auto* sec75 = archive.find_section(75)) {
            loaded_page_indent = decode_bow_map_string_block_section(*sec75);
        }
        if (const auto* sec76 = archive.find_section(76)) {
            loaded_current_indent = decode_bow_map_string_block_section(*sec76);
        }
        std::map<std::string, BowGlyphSnapshot> bow_glyphs;
        if (const auto* sec18 = archive.find_section(18)) {
            bow_glyphs = decode_bow_glyph_map_section(*sec18);
        }
        std::string selected_msg;
        if (const auto* sec11 = archive.find_section(11)) {
            selected_msg = decode_bow_string_section(*sec11);
        }

        auto handlers = event_handlers;
        constexpr std::array<std::pair<std::uint32_t, std::size_t>, 7> handler_tags{{
            {34, 0}, {38, 1}, {50, 2}, {80, 3}, {69, 4}, {70, 5}, {84, 6}}};
        for (const auto& [tag, index] : handler_tags)
            if (const auto* section = archive.find_section(tag))
                handlers[index] = decode_bow_string_section(*section);
        for (const auto& handler : handlers) validate_handler_path(handler);
        if (!rebuild_options.use_default_for_missing_layer_shader && (file.empty() || handlers[5].empty())) {
            for (const auto& [_, blocks] : stage_layers)
                for (const auto& command : blocks) {
                    if (command.name != "lyprop") continue;
                    const auto shader = command.parameters.find("shader");
                    if (shader != command.parameters.end() && !shader->second.empty()
                        && !layer_shaders.find(shader->second))
                        throw std::runtime_error("BOWS load requires registered layer shader: " + shader->second);
                }
        }

        if (bow_glyphs.size() > FontState::maximum_messages)
            throw std::length_error("BOWS glyph configuration exceeds message budget");
        for (const auto& [name, glyph] : bow_glyphs) {
            if (name.size() > FontState::maximum_message_bytes || name.find('\0') != name.npos
                || glyph.layer.size() > LayerTree::maximum_name_bytes || glyph.layer.find('\0') != glyph.layer.npos
                || glyph.rp_layer.size() > LayerTree::maximum_name_bytes || glyph.rp_layer.find('\0') != glyph.rp_layer.npos)
                throw std::invalid_argument("invalid BOWS glyph configuration name");
        }

        auto modes = mode_events.snapshot();
        for (std::size_t i = 0; i < modes.blocks.size(); ++i)
            if (const auto* section = archive.find_section(static_cast<std::uint32_t>(40 + i))) {
                auto block = decode_bow_block_section(*section);
                if (block.name.empty()) modes.blocks[i].reset();
                else modes.blocks[i] = std::move(block);
            }
        OwnedModeEvents staged_modes;
        staged_modes.restore_snapshot(modes);
        auto windows = window_events.snapshot();
        if (const auto* section = archive.find_section(77)) {
            auto block = decode_bow_block_section(*section);
            if (block.name.empty()) windows.default_block.reset();
            else windows.default_block = std::move(block);
        }
        if (const auto* section = archive.find_section(83))
            windows.keyed = decode_bow_map_i32_block_section(*section);
        OwnedWindowEvents staged_windows;
        staged_windows.restore_snapshot(windows);
        KeyConfiguration staged_key_configuration;
        staged_key_configuration.restore_snapshot(archive.find_section(65)
            ? decode_bow_key_config_section(*archive.find_section(65)) : key_configuration.snapshot());
        auto key_snapshot = key_events.snapshot();
        if (const auto* section = archive.find_section(56))
            key_snapshot.decide = decode_bow_map_i32_block_section(*section);
        if (const auto* section = archive.find_section(78))
            key_snapshot.push = decode_bow_map_i32_block_section(*section);
        for (auto* bank : {&key_snapshot.decide, &key_snapshot.push})
            for (auto& [_, block] : *bank) if (block.line < 0) block.line = 0;
        key_events::OwnedKeyEvents staged_keys;
        staged_keys.restore(key_snapshot);
        if (!key_events.can_swap(staged_keys))
            throw std::logic_error("BOWS key event publication is unavailable");

        const auto text_before = text_layers.snapshot();
        auto stack = text_before.stack;
        if (const auto* section = archive.find_section(12))
            stack = decode_bow_string_vec_section(*section);
        std::set<std::string> layered_names;
        if (const auto* section = archive.find_section(64)) {
            const auto names = decode_bow_string_vec_section(*section);
            layered_names.insert(names.begin(), names.end());
        } else {
            for (const auto& [name, layered] : text_before.layered)
                if (layered) layered_names.insert(name);
        }
        const auto validate_message_name = [](const std::string& name) {
            if (name.size() > FontState::maximum_message_bytes || name.find('\0') != name.npos)
                throw std::invalid_argument("invalid BOWS message name");
        };
        if (has_text_selection) validate_message_name(selected_msg);
        for (const auto& name : layered_names) {
            validate_message_name(name);
            (void)LayerPath::parse(name);
        }
        for (const auto& [name, _] : text_history) validate_message_name(name);
        for (const auto* blocks : {&loaded_page_prohibit, &loaded_current_prohibit,
                                   &loaded_page_indent, &loaded_current_indent})
            for (const auto& [name, _] : *blocks) validate_message_name(name);
        const auto* font_section = archive.find_section(25);
        auto raw_fonts = font_section ? decode_bow_message_fonts(*font_section) : BowFontTable{};
        const auto project_page_font = [&](const BowFontProperty& record) {
            auto style = project_native_bow_font(record);
            if (style && rebuild_options.text_layout && !text_layers.continuous_layout_enabled()) {
                // The native format writes concrete defaults even when the
                // embedding supplied all glyph geometry through text_layout.
                static const auto implicit_layout =
                    project_native_bow_font(native_bow_font(FontStyle{})).value().layout;
                if (style->layout == implicit_layout) style->layout = {};
            }
            return style;
        };
        std::optional<FontStyle> staged_default_font;
        std::map<std::string, FontStack, std::less<>> staged_page_fonts;
        bool retained_unprojected_fonts = false;
        if (const auto* section = archive.find_section(63)) {
            const auto native_default = decode_bow_font_defaults(*section);
            FontStyle initial;
            initial.hung = true;
            const auto placeholder = native_bow_font(initial);
            // Earlier Selenis slots have an empty font map and the exact
            // constructor placeholder. There is no saved runtime font in it.
            const bool blank = raw_fonts.empty() && native_default.face.empty() && native_default.ruby_face.empty()
                && native_default.words == placeholder.words && native_default.present == placeholder.present;
            if (!blank) {
                staged_default_font = project_page_font(native_default);
                retained_unprojected_fonts = !staged_default_font;
            }
        }
        for (const auto& [name, records] : raw_fonts) {
            FontStack styles;
            styles.reserve(records.size());
            for (const auto& record : records) {
                auto style = project_page_font(record);
                if (!style) {
                    retained_unprojected_fonts = true;
                    break;
                }
                styles.push_back(std::move(*style));
            }
            if (!styles.empty() && styles.size() == records.size())
                staged_page_fonts.emplace(name, std::move(styles));
        }
        auto tween_banks = text_before.tween_configuration;
        auto tween_presence = text_before.tween_bank_presence;
        constexpr std::array<std::uint32_t, 4> tween_tags{13, 14, 59, 60};
        for (std::size_t kind = 0; kind < tween_tags.size(); ++kind) {
            const auto* section = archive.find_section(tween_tags[kind]);
            if (!section) continue;
            for (auto& [name, banks] : tween_banks) {
                banks[kind].clear();
                tween_presence[name][kind] = false;
            }
            for (const auto& [name, bank] : decode_bow_text_tween_map_section(*section)) {
                tween_presence[name][kind] = true;
                auto& target = tween_banks[name][kind];
                for (const auto& value : bank) {
                    target.push_back(from_bows_text_tween(value));
                }
            }
        }
        for (auto it = tween_presence.begin(); it != tween_presence.end();) {
            if (std::none_of(it->second.begin(), it->second.end(), [](bool value) { return value; })) {
                tween_banks.erase(it->first);
                it = tween_presence.erase(it);
            } else ++it;
        }
        text_layers.validate_bows_configuration(stack, tween_banks, tween_presence);

        // Section 24 reuses existing message receivers and may add new ones.
        // Admit their combined names before clearing the current page or scene.
        std::set<std::string> msg_layer_ids;
        for (const auto* blocks : {&loaded_page_prohibit, &loaded_page_indent})
            for (const auto& [id, _] : *blocks) msg_layer_ids.insert(id);
        for (const auto& [id, _] : text_history) msg_layer_ids.insert(id);
        for (const auto& [id, _] : tween_banks) msg_layer_ids.insert(id);
        auto required_messages = msg_layer_ids;
        for (const auto& [name, _] : text_before.layered) required_messages.insert(name);
        required_messages.insert(layered_names.begin(), layered_names.end());
        required_messages.insert(stack.begin(), stack.end());
        for (const auto& [name, _] : staged_page_fonts) required_messages.insert(name);
        if (has_text_selection) required_messages.insert(selected_msg);
        if (required_messages.size() > FontState::maximum_messages)
            throw std::length_error("BOWS text replay exceeds message budget");

        MacroCommands staged_macros(asb_identifier_policy);
        for (const auto& mf : macro_files) {
            if (!mf.empty()) staged_macros.add({"macroadd", {{"file", mf}}, {}, -1});
        }

        retire_missing_layer_tween_owners();
        for (auto& mf : macro_files) {
            if (!mf.empty()) ensure_script_program(mf);
        }
        for (auto& c : caller_carets) {
            if (!c.path.empty()) ensure_script_program(c.path);
        }
        if (!active_caret.path.empty()) {
            ensure_script_program(active_caret.path);
        }

        auto state = export_portable_script_state(
            script, commands, variables, options.limits.script.state);
        PortableScriptBindings script_bindings;
        std::map<std::string, std::uint32_t, std::less<>> prog_ids;
        for (const auto& p : state.programs) {
            script_bindings.programs.emplace(p.id, p.source_name);
            prog_ids.emplace(p.source_name, p.id);
        }

        state.started = !active_caret.path.empty() || !caller_carets.empty();
        state.clock.reset();
        if (state.started)
            state.clock = script_clock_recorded ? script_now : static_cast<std::uint32_t>(host->milliseconds());

        const auto current_vars = variables.snapshot();
        state.variables.characters.clear();
        state.variables.entries.clear();
        for (const auto& [k, v] : current_vars.entries) {
            if (variable_state_preserves(k) || k.compare(0, 4, "ini.") == 0) {
                state.variables.entries.emplace(k, v);
            }
        }
        for (const auto& [k, v] : bow_vars.variables) {
            if (variable_state_exports(k)) {
                state.variables.entries.insert_or_assign(
                    k, ScriptValue(std::in_place_type<std::string>, v));
            }
        }
        state.variables.locals.clear();
        state.variables.locals.resize(caller_carets.size());
        for (std::size_t i = 0; i < caller_carets.size() && i < bow_vars.local_scopes.size(); ++i) {
            for (const auto& [k, v] : bow_vars.local_scopes[i][0]) {
                state.variables.locals[i].entries.emplace(
                    k, ScriptValue(std::in_place_type<std::string>, v));
            }
        }

        const auto build_frame = [&](const BowCaretSnapshot& c, std::uint32_t depth) {
            PortableScriptFrame f;
            // Native load does not restore the wait-reason flags that consult the deadline; later effects are UNKNOWN.
            const auto found_prog = prog_ids.find(c.path);
            if (found_prog != prog_ids.end()) {
                f.program = found_prog->second;
                const auto max_blocks = state.programs[f.program - 1].blocks;
                const auto raw_idx = c.block_index < 0 ? 0u : static_cast<std::uint32_t>(c.block_index);
                f.index = std::min(raw_idx, max_blocks);
            } else if (c.path.empty() && c.block_index == 0 && depth && c.field1 == 0) {
                // The BOWS wire has no origin field. A suspended running caret
                // without a program or cursor belongs to the FIFO handler frame.
                f.origin = ScriptFrameOrigin::event_handler;
            }
            f.variable_depth = depth;
            f.status = (c.field1 == 0 || c.field1 == 1 || c.field1 == 3 || c.field1 == 15) ? c.field1 : 0;
            const std::size_t start_idx =
                (c.macro_block_index > 0 && static_cast<std::size_t>(c.macro_block_index) <= c.macro_blocks.size())
                    ? static_cast<std::size_t>(c.macro_block_index)
                    : 0u;
            for (std::size_t j = start_idx; j < c.macro_blocks.size(); ++j) {
                ScriptTag mb = c.macro_blocks[j];
                if (mb.line < 0) mb.line = 0;
                if (!mb.name.empty()) f.commands.push_back(std::move(mb));
            }
            return f;
        };

        state.callers.clear();
        state.callers.reserve(caller_carets.size());
        for (std::size_t i = 0; i < caller_carets.size(); ++i) {
            state.callers.push_back(build_frame(caller_carets[i], static_cast<std::uint32_t>(i + 1)));
        }
        state.live = build_frame(active_caret, static_cast<std::uint32_t>(caller_carets.size()));

        SlotPreparationCredit rollback_credit{options.preparation_bytes};
        // Existing Surface pixels are leased, so they are not charged again.
        // The recovery snapshot owns script/variable copies and scene metadata.
        for (unsigned copy = 0; copy < 4; ++copy) rollback_credit.charge(bytes.size());
        rollback_credit.charge(script.registry_byte_count());
        rollback_credit.charge(variables.byte_count());
        rollback_credit.charge(backlog.byte_count());
        rollback_credit.charge(staged_backlog.byte_count());
        rollback_credit.charge(layer_timeline.metadata_bytes());
        auto rollback = std::make_shared<BowsLoadRollback>(*this);
        rollback_credit.charge(rollback->current_scene.metadata_bytes());
        rollback_credit.charge(rollback->next_scene.metadata_bytes());
        rollback_credit.charge(rollback->lua.capture(lua, rollback_credit.available(), tag_filter, event_filter, log_filter));
        rollback->begin();
        try {
        // Rev3294 Init(true) retires the deferred listener deque before
        // restoring the slot. Rollback still owns the live queue on failure.
        deferred_layer_events.clear();
        restore_portable_script_state(
            script, commands, variables, state, script_bindings, options.limits.script.state);
        click_waiting = (script.status() == 1);
        static_assert(std::is_nothrow_move_assignable_v<MacroCommands>);
        macros = std::move(staged_macros);

        static_assert(std::is_nothrow_move_assignable_v<AutomodeCommandState>);
        static_assert(std::is_nothrow_copy_assignable_v<SkipCommandState>);
        static_assert(std::is_nothrow_copy_assignable_v<AutosavePolicy>);
        static_assert(std::is_nothrow_copy_assignable_v<DebugCommandState>);
        event_handlers = std::move(handlers);
        mode_events.swap(staged_modes);
        window_events.swap(staged_windows);
        key_configuration.swap(staged_key_configuration);
        key_events.swap(staged_keys);
        automode = std::move(staged_automode);
        skip = staged_skip;
        autosave = staged_autosave;
        debug_command = staged_debug;
        rclick_allowed = staged_rclick;
        hide_allowed = staged_hide;
        backlog.swap(staged_backlog);
        backlog_directional.swap(staged_backlog_directional);
        if (retained_unprojected_backlog_fonts)
            observe_runtime_diagnostic("bows_font_projection", file,
                "BOWS backlog has native-only font fields; their wire records were retained", {});
        if (icon_section) backlog_icons.swap(staged_icons);
        if (hide_section) backlog_hide_layers.swap(staged_hidden);
        if (message_section) {
            if (!staged_backlog_message.empty())
                (void)RuntimeTextAccess::ensure_message(text_layers, staged_backlog_message);
            backlog_message_layer.swap(staged_backlog_message);
            backlog_message_layer_configured = true;
        }
        read_tracking.apply({staged_reads, false});
        avoid.swap(staged_avoid);
        bows_page_prohibit.swap(loaded_page_prohibit);
        bows_current_prohibit.swap(loaded_current_prohibit);
        bows_page_indent.swap(loaded_page_indent);
        bows_current_indent.swap(loaded_current_indent);

        static_assert(std::is_nothrow_move_assignable_v<decltype(loaded_bows_archive)>);
        loaded_bows_archive = std::move(archive);
        active_glyph.clear();
        homing_glyph.reset();
        active_glyph_homing = false;
        const auto replay = [&](const ScriptTag& command, const auto& operation) {
            try {
                operation();
                return true;
            } catch (const std::length_error&) {
                throw;
            } catch (const std::bad_alloc&) {
                throw;
            } catch (const std::exception& error) {
                observe_runtime_diagnostic("bows_replay_failed", command.source,
                    "BOWS replay " + command.name + ": " + error.what(), command);
                return false;
            }
        };

        // 1. Clear unprotected stage layers (CSaveData::Deserialize 0x76d6ec).
        clear_unprotected_bows_stage_layers();
        bows_stage_layers.clear();

        // 2. Restore message layers: Section 66/75 (0x76d860-0x76dae8) and Section 24
        //    (0x76db20-0x76de04, text command dispatch at 0x76dcd4), then restore
        //    selected message layer Section 11 (0x76de08-0x76de90).
        {
        struct StageReplayGuard {
            bool& active;
            bool previous;
            explicit StageReplayGuard(bool& value) noexcept : active(value), previous(value) { active = true; }
            ~StageReplayGuard() { active = previous; }
        } guard(replaying_bows_stage);
        const auto layered_map = text_layers.snapshot().layered;
        for (const auto& [existing_id, _] : layered_map) {
            ScriptTag chg_tag{"chgmsg", {{"id", existing_id}}, {}, -1};
            if (!replay(chg_tag, [&] { consume_text_command(chg_tag); })) continue;
            const ScriptTag clear{"rp", {{"backlog", "0"}}, {}, -1};
            replay(clear, [&] { consume_rp(clear); });
            const ScriptTag close{"/chgmsg", {}, {}, -1};
            replay(close, [&] { consume_text_command(close); });
        }
        for (const auto& [name, layered] : layered_map) {
            if (!layered || layered_names.count(name)) continue;
            const ScriptTag change{"chgmsg", {{"id", name}, {"layered", "0"}, {"stack", "0"}}, {}, -1};
            replay(change, [&] { consume_text_command(change); });
        }
        for (const auto& name : layered_names) {
            const auto existing = layered_map.find(name);
            if (existing != layered_map.end() && existing->second) continue;
            const ScriptTag change{"chgmsg", {{"id", name}, {"layered", "1"}, {"stack", "0"}}, {}, -1};
            replay(change, [&] { consume_text_command(change); });
        }
        for (const auto& [name, _] : staged_page_fonts)
            (void)RuntimeTextAccess::ensure_message(text_layers, name);
        text_layers.restore_bows_fonts(staged_default_font, staged_page_fonts);
        if (retained_unprojected_fonts)
            observe_runtime_diagnostic("bows_font_projection", file,
                "BOWS has font fields outside the current Text receiver; their native records were retained", {});
        for (const auto& layer_id : msg_layer_ids) {
            ScriptTag chg_tag{"chgmsg", {{"id", layer_id}}, {}, -1};
            if (!replay(chg_tag, [&] { consume_text_command(chg_tag); })) continue;
            const ScriptTag clear{"rp", {{"backlog", "0"}}, {}, -1};
            replay(clear, [&] { consume_rp(clear); });
            for (const auto* blocks : {&bows_page_prohibit, &bows_page_indent}) {
                const auto it = blocks->find(layer_id);
                if (it == blocks->end() || it->second.name.empty() || !text_layers.handles(it->second.name)) continue;
                auto command = it->second;
                command.line = -1;
                replay(command, [&] { consume_text_command(command, false); });
            }
            if (const auto it = text_history.find(layer_id); it != text_history.end()) {
                for (auto command : it->second) {
                    if (command.name == "scein" || command.name == "sceout") continue;
                    command.line = -1;
                    if (command.name == "glyph") replay(command, [&] { consume_glyph(command); });
                    else if (text_layers.handles(command.name))
                        replay(command, [&] { consume_text_command(command); });
                    else replay(command, [&] {
                        throw std::invalid_argument("unsupported BOWS text replay command");
                    });
                }
            }
            const ScriptTag close{"/chgmsg", {}, {}, -1};
            replay(close, [&] { consume_text_command(close); });
        }
        auto message_names = text_layers.snapshot().layered;
        for (const auto& name : stack) {
            if (message_names.count(name)) continue;
            const ScriptTag change{"chgmsg", {{"id", name}, {"stack", "0"}}, {}, -1};
            if (replay(change, [&] { consume_text_command(change); }))
                message_names.emplace(name, false);
        }
        if (has_text_selection) {
            ScriptTag chg_tag{"chgmsg", {{"id", selected_msg}, {"stack", "0"}}, {}, -1};
            replay(chg_tag, [&] { consume_text_command(chg_tag); });
        }
        text_layers.restore_bows_configuration(stack, tween_banks, tween_presence);

        // 3. v1003 jump (0x76dea0 -> 0x76e214), then Section 26 two-pass stage replay:
        //    Pass 1 (0x76e3b4): lyc, anime, video.
        {
        CommandPolicyScope scope(native_command_returns());
        {
        struct RetireSlotPredecode {
            SurfaceCache* cache;
            ~RetireSlotPredecode() { if (cache) cache->retire_unused_predecoded_images(); }
        } predecode{file.empty() ? nullptr : predecode_bows_stage_images(stage_layers)};
        for (const auto& [_, cmds] : stage_layers) {
            for (const auto& raw_cmd : cmds) {
                if (raw_cmd.name != "lyc" && raw_cmd.name != "anime" && raw_cmd.name != "video") continue;
                ScriptTag cmd = raw_cmd;
                cmd.line = -1;
                if (cmd.name == "lyc") {
                    const auto file_it = cmd.parameters.find("file");
                    if (file_it != cmd.parameters.end()) {
                        const auto path = bows_layer_file(file_it->second);
                        if (path.size() != file_it->second.size())
                            file_it->second = std::string(path);
                    }
                    replay(cmd, [&] {
                        edit_ordinary_layer(cmd);
                        record_bows_stage_command(cmd);
                        if (cmd.parameters.count("x") || cmd.parameters.count("y")
                            || cmd.parameters.count("left") || cmd.parameters.count("top")
                            || cmd.parameters.count("alpha") || cmd.parameters.count("visible")) {
                            ScriptTag prop = cmd;
                            prop.name = "lyprop";
                            if (const auto x = prop.parameters.find("x"); x != prop.parameters.end())
                                prop.parameters.try_emplace("left", x->second);
                            if (const auto y = prop.parameters.find("y"); y != prop.parameters.end())
                                prop.parameters.try_emplace("top", y->second);
                            edit_ordinary_layer(prop);
                        }
                    });
                } else if (cmd.name == "anime") {
                    replay(cmd, [&] {
                        consume_anime(cmd);
                        record_bows_stage_command(cmd);
                    });
                } else if (cmd.name == "video") {
                    replay(cmd, [&] {
                        consume_video(cmd);
                        record_bows_stage_command(cmd);
                    });
                }
            }
        }
        }
        //    Pass 2 (0x76e5d0): remaining stage commands (lyprop, lyevent, lydel, lytween, lytweendel).
        // These setters change Scene nodes, outside the message-local envelopes.
        // Event registration leaves text geometry alone. Discard the reuse before
        // commands that can load resources, rebind owners, or update actual text.
        BowsTextEnvelopes text_envelopes;
        const auto preserves_text = [](const ScriptTag& command) {
            if (command.name == "lyevent") return true;
            if (command.name != "lyprop") return false;
            return std::all_of(command.parameters.begin(), command.parameters.end(), [](const auto& field) {
                const auto& key = field.first;
                return layer_transform_field(key) || layer_ignored_creation_field(key)
                    || key == "id" || key == "alpha" || key == "visible" || key == "clip"
                    || key == "clickablethreshold" || key == "colormultiply"
                    || key == "intermediate_render" || key == "grayscale" || key == "negative";
            });
        };
        for (const auto& [_, cmds] : stage_layers) {
            for (const auto& raw_cmd : cmds) {
                if (raw_cmd.name == "lyc" || raw_cmd.name == "anime" || raw_cmd.name == "video") continue;
                ScriptTag cmd = raw_cmd;
                cmd.line = -1;
                const bool reuse_text = preserves_text(cmd);
                if (!reuse_text) text_envelopes.clear();
                const bool replayed = replay(cmd, [&] {
                    if (cmd.name == "lyprop") {
                        if (!consume_backlog_properties(cmd)) {
                            edit_ordinary_layer(cmd, reuse_text ? &text_envelopes : nullptr);
                            record_bows_stage_command(cmd);
                        } else {
                            text_envelopes.clear();
                        }
                    } else if (cmd.name == "lyevent" || builtin_command_route(cmd.name) == "lydel") {
                        edit_ordinary_layer(cmd);
                        record_bows_stage_command(cmd);
                    } else if (cmd.name == "lytween") {
                        try { schedule_layer_tween(cmd, /*restoring_bows=*/true); }
                        catch (...) { layer_tween_sequence.reset(); throw; }
                    } else if (cmd.name == "lytweendel") {
                        finish_layer_tweens(cmd);
                        record_bows_stage_command(cmd);
                    } else {
                        throw std::invalid_argument("unsupported BOWS stage replay command");
                    }
                });
                if (!replayed) text_envelopes.clear();
            }
        }
        }
        static_assert(std::is_nothrow_move_assignable_v<decltype(bows_stage_layers)>);
        bows_stage_layers = std::move(stage_layers);
        }

        // 4. Traverse Section 18 Glyph independent domain (read at 0x76ca20, traversed at 0x76e644-0x76e824)
        //    after stage commands are installed so glyph layers can be hidden/attached.
        if (has_glyph_bank) {
            glyph_configurations.clear();
            for (const auto& [msg_id, g] : bow_glyphs) {
                GlyphConfiguration cfg;
                cfg.enabled = g.enabled;
                cfg.rp_enabled = g.rp_enabled;
                cfg.homing = g.homing;
                cfg.layer = g.layer;
                cfg.rp_layer = g.rp_layer;
                cfg.left = g.left;
                cfg.top = g.top;
                cfg.rp_left = g.rp_left;
                cfg.rp_top = g.rp_top;
                glyph_configurations.emplace(msg_id, std::move(cfg));
            }
        }
        for (const auto& [msg_id, cfg] : glyph_configurations) {
            const ScriptTag command{"glyph", {{"id", msg_id}}, {}, -1};
            replay(command, [&] {
                auto hide = stage_glyph_visibility(
                    cfg.enabled ? std::string_view(cfg.layer) : std::string_view{},
                    false, nullptr,
                    cfg.rp_enabled ? std::string_view(cfg.rp_layer) : std::string_view{});
                precheck_glyph_visibility(hide.get());
                commit_glyph_visibility(hide.get());
            });
        }

        // 5. Init(true) replaces both sound managers before replay. Retire
        //    even sounds with no saved command, including one-shot voices.
        audio.reset_playback();
        sound_finish_events.clear();
        sound_finish_bytes = 0;
        sound_completions.clear();
        sound_completion_index = 0;
        sound_completions_reported = false;
        saved_seplay.swap(staged_seplay);
        // Replay the default sound goal (0x76e828), then Section 53 SE.
        // The saved records survive native skip suppression and failed Open.
        if (default_sound) {
            replay(*default_sound, [&] { play_sound(*default_sound, false); });
        }
        saved_default_sound.swap(default_sound);
        for (const auto& [_, se] : seplays) {
            if (builtin_command_route(se.name) == "seplay")
                replay(se, [&] { play_sound(se, false); });
        }

        // Deserialize restores the caret before publishing mode-out events.
        // Each event may change the live state seen by the next mode publisher.
        sync_return_input();
        auto next_auto = automode;
        const auto auto_out = set_automode_mode(next_auto, false, false, automode_wait_context());
        publish_automode(std::move(next_auto), auto_out);
        if (skip.command_skip) {
            auto next_skip = skip;
            const auto skip_out = set_command_skip_mode(next_skip, false, false);
            publish_command_skip(next_skip, skip_out);
        }
        publish_control_skip(false);

        // Disk Load calls onLoad after Deserialize. CommandLoad then passes the
        // original block to CommandTrans if it contains type.
        if (!file.empty()) {
            bool model_requested = false;
            struct ObserveMissingModel {
                bool*& target;
                bool* previous;
                ObserveMissingModel(bool*& value, bool& request)
                    : target(value), previous(std::exchange(value, &request)) {}
                ~ObserveMissingModel() { target = previous; }
            } observe_missing_model(bows_serica_create_requested, model_requested);
            slot_file_notification(5, file);
            if (model_requested)
                throw std::runtime_error("BOWS story slot requires Serica to restore an E-mote layer");
        }
        if (!rebuild_options.use_default_for_missing_layer_shader) validate_bows_draw_programs();
        text_layers.finish_tweens();
        if (transition) {
            if (!consume_scene_transition(*transition)) throw std::runtime_error("BOWS load transition rule is unavailable");
        } else if (!command && publish_immediately && buffered_layers()) {
            // Direct host loads publish immediately. Script loads (Rev3294 CommandLoad)
            // and debugSkip completion (Rev3294 Execute -> CSaveData::Deserialize ->
            // onDebugSkipOut) leave NEXT unpublished for Lua fixups and flip/trans.
            publish_ordinary_layers();
        }
        if (transition) {
            rollback->publish_audio();
            bows_transition_rollback = std::move(rollback);
            bows_transition_completed = !scene_transition;
        } else rollback->accept();
        } catch (...) {
            rollback->rollback();
            bows_failure_restored = true;
            throw;
        }
    }
    struct NativeBowsLoadScope {
        bool& busy;
        explicit NativeBowsLoadScope(bool& flag) : busy(flag) {
            if (busy) throw std::logic_error("recursive BOWS reconstruction");
            busy = true;
        }
        ~NativeBowsLoadScope() { busy = false; }
    };
    void reconstruct_debug_skip() {
        // Execute rebuilds in the live Lua VM without a named slot, persistence,
        // onSave or onLoad. Headless runtimes have the same in-memory limits.
        const RuntimeSlotOptions defaults;
        const auto& options = slot_options ? *slot_options : defaults;
        NativeBowsLoadScope loading(slot_busy);
        bows_failure_restored = false;
        const auto bytes = encode_native_bows_slot(options);
        if (bytes.size() > options.limits.slot.container_bytes || bytes.size() > options.preparation_bytes / 4)
            throw std::length_error("debug skip BOWS reconstruction exceeds slot budget");
        load_native_bows_slot(bytes, {}, nullptr, false);
    }
    std::string save_slot_memory() {
        // A script-issued save can follow same-call deletions; apply the
        // pending owner cancellation that the next frame or public entry runs.
        retire_missing_layer_tween_owners();
        const bool native_bows = slot_options && slot_options->write_native_bows;
        require_slot_boundary(true, native_bows);
        if (native_bows) return encode_native_bows_slot(*slot_options);
        SlotRecord rec;
        (void)capture_slot(1,{},&rec);
        auto schema=runtime_slot_schema(slot_options->compatibility,slot_options->limits);
        schema.joint_validate={};
        return encode_portable_slot(rec,schema,slot_options->limits.slot);
    }
    void load_slot(std::string_view bytes, bool native_bows, std::string_view file = {},
                   const ScriptTag* command = nullptr) {
        if (bows_transition_completed) accept_bows_transition();
        bows_failure_restored = false;
        if (!native_bows) retire_missing_layer_tween_owners();
        require_slot_boundary(false, native_bows, !file.empty());
        if(!runtime_owner)throw std::logic_error("slot publication requires its Runtime owner");
        if(bytes.size()>slot_options->limits.slot.container_bytes)throw std::length_error("slot byte budget exceeded");
        if (native_bows) {
            if (bytes.size() > slot_options->preparation_bytes / 4)
                throw std::length_error("BOWS archive exceeds preparation budget");
            if (scene_transition || script.scene_transition_active() || has_fullscreen_video() || script.fullscreen_video_active()
                || script.dialog_active() || modal_dialog.pending() || hide_previous_status || project_message_hidden
                || backlog_previous_status || backlog_preparing_activity || avoid_active || debug_skip_target)
                throw std::logic_error("BOWS load requires an ordinary stage without an active presentation");
            const auto* transition = command && command->parameters.count("type") ? command : nullptr;
            if (transition) {
                if (const auto type = scene_transition_type(*transition))
                    (void)validate_scene_transition_request(*transition, *type);
            }
            NativeBowsLoadScope loading(slot_busy);
            load_native_bows_slot(bytes, file, command);
            return;
        }
        if (slot_options->write_native_bows)
            throw std::invalid_argument("story slot requires BOWS v1003");
        SlotPreparationCredit credit{slot_options->preparation_bytes,
            slot_live_preparation_bytes()};
        const auto charge=[&](std::size_t value){credit.charge(value);};
        for(unsigned i=0;i<4;++i)charge(bytes.size());
        slot_busy=true;
        const bool previous_running=running;running=true;slot_reconstruction=true;
        try {
            auto decode_limits=slot_options->limits;
            decode_limits.images.max_rgba_bytes=std::min(decode_limits.images.max_rgba_bytes,credit.available()/2);
            if(!decode_limits.images.max_rgba_bytes)
                throw std::length_error("joint slot image decode lacks preparation credit");
            const auto saved=decode_runtime_slot_state(bytes,slot_options->compatibility,decode_limits);
            charge_decoded_event_storage(credit,saved.extras);
            charge_decoded_view_cell_storage(credit,saved.views);
            // Dimensions/PCM frames are validated pure archive values. Charge
            // the decoded resource table and owner copy before opening sources.
            for(const auto& image:saved.images.images) {
                const auto size=std::size_t(image.width)*image.height*4;charge(size);charge(size);
            }
            for(const auto& source:saved.audio.sources) {
                if (source.origin.kind==AudioSourceKind::resource) continue;
                const auto size=std::size_t(source.frames)*source.channels*sizeof(std::int16_t);charge(size);charge(size);
            }
            for(const auto& face:saved.text.font_archive.faces){charge(face.encoded_bytes);charge(face.encoded_bytes);}
            for(const auto& container:saved.views.containers)for(const auto& face:container.text.font_archive.faces){charge(face.encoded_bytes);charge(face.encoded_bytes);}
            auto candidate=prepare_slot_owner(saved,credit);
            runtime_owner->publish_slot_owner(std::move(candidate));
        } catch(...) {slot_busy=false;slot_reconstruction=false;running=previous_running;throw;}
        slot_busy=false;slot_reconstruction=false;running=previous_running;
    }
    void load_slot_memory(std::string_view bytes) {
        revoke_touch_release();
        load_slot(bytes, is_native_bow_magic(bytes, "BOWS"));
    }
    SlotPublishResult save_slot_disk(std::string_view file) {
        // A script-issued save can follow same-call deletions; apply the
        // pending owner cancellation that the next frame or public entry runs.
        retire_missing_layer_tween_owners();
        require_slot_boundary(true, true, true);
        if(!story_slot_store)throw std::logic_error("named save requires the explicit StorySlotStore");
        slot_busy=true;
        try {
            const auto flush_before = slot_options && slot_options->store
                ? slot_options->store->flush_stats() : IsolatedFileStore::FlushStats{};
            const auto t0 = std::chrono::steady_clock::now();
            slot_file_notification(4,file);
            const auto t1 = std::chrono::steady_clock::now();
            slot_busy=false;retire_missing_layer_tween_owners();require_slot_boundary(true, true, true);slot_busy=true;
            SlotPublishResult result;
            auto encoded = encode_native_bows_slot(*slot_options);
            const auto t2 = std::chrono::steady_clock::now();
            story_slot_store->publish(file, std::move(encoded));
            const auto t3 = std::chrono::steady_clock::now();
            result.disposition = SlotPublishDisposition::committed;
            result.visible_generation = 1; // BOWS has no wire generation.
            const auto t4 = std::chrono::steady_clock::now();
            if(variable_persistence) {
                const auto warn_partial = [&](const char* detail) noexcept {
                    // The story is already durable. Report the independent failure even
                    // to script callers, which do not receive SlotPublishResult. Never
                    // re-enter Lua or turn a reporting failure into a failed story save.
                    constexpr auto partial = "story committed; independent global/system save failed";
                    try {
                        result.detail = partial;
                        if (detail) { result.detail += ": "; result.detail += detail; }
                    } catch (...) { result.detail.clear(); }
                    try { record("save_global_failed", file, result.detail.empty() ? partial : result.detail); }
                    catch (...) { if (dropped != SIZE_MAX) ++dropped; }
                };
                try { variable_persistence->save(variables, read_tracking, true); }
                catch (const std::exception& error) { warn_partial(error.what()); }
                catch (...) { warn_partial(nullptr); }
            }
            const auto t5 = std::chrono::steady_clock::now();
            const auto flush_after = slot_options && slot_options->store
                ? slot_options->store->flush_stats() : IsolatedFileStore::FlushStats{};
            const auto to_us = [](auto a, auto b) {
                return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(b - a).count());
            };
            result.timing.on_save_us = to_us(t0, t1);
            result.timing.encode_us = to_us(t1, t2);
            result.timing.slot_write_us = to_us(t2, t3);
            result.timing.global_mirror_us = to_us(t4, t5);
            result.timing.flush_calls = flush_after.flush_calls - flush_before.flush_calls;
            result.timing.flush_us = flush_after.flush_us - flush_before.flush_us;
            slot_busy=false;return result;
        } catch(...) {slot_busy=false;throw;}
    }
    void load_slot_disk(std::string_view file, const ScriptTag* command = nullptr) {
        retire_missing_layer_tween_owners();
        revoke_touch_release();
        require_slot_boundary(false, true, true);
        if(!story_slot_store)throw std::logic_error("named load requires the explicit StorySlotStore");
        // Disk Load force-saves the independent current global/system/read domain
        // before opening its story file, as observed at the pinned native entry.
        if(variable_persistence)variable_persistence->save(variables,read_tracking,true);
        // A BOWS load replays into the live owner and stages no second owner
        // (Rev3294 CSaveData::Deserialize 0x76c3b0 likewise restores in place),
        // so live bytes are not part of its peak; only the archive is bounded.
        const auto available = slot_options->preparation_bytes;
        auto bytes = story_slot_store->read(file, available / 4);
        if(!bytes && resources) {
            const auto key = resource_key(file);
            auto candidate = resources->read("save/" + key);
            if (!candidate) candidate = resources->read(key);
            if (candidate && candidate->size() <= available / 4 && is_native_bow_magic(*candidate, "BOWS")) {
                bytes = std::move(candidate);
            }
        }
        if(!bytes)throw std::runtime_error("story slot is absent");
        load_slot(*bytes, true, file, command);
    }
    void save_slot_screenshot(const ScriptTag& tag) {
        require_surface_owner();
        if(!screenshot_output)throw std::logic_error("savess requires a configured screenshot store");
        for(const auto& field:tag.parameters)
            if(field.first!="file" && field.first!="width" && field.first!="height" && !event_routing_field(tag,field.first))
                throw std::invalid_argument("savess supports file and bounded width/height");
        const auto file=tag.parameters.find("file");
        if(file==tag.parameters.end() || file->second.empty())throw std::invalid_argument("savess requires a file");
        const auto dimension=[&](const char* name,unsigned fallback) {
            const auto field=tag.parameters.find(name);
            const auto value=field==tag.parameters.end()?static_cast<std::int32_t>(fallback):sound_integer(field->second);
            if(value>static_cast<std::int32_t>(layer_scene_policy.render.max_dimension))
                throw std::invalid_argument("savess dimensions are outside the explicit frame budget");
            return value;
        };
        const auto width=dimension("width",screen_dimensions?screen_dimensions->width:(slot_options?slot_options->thumbnail_width:0));
        const auto height=dimension("height",screen_dimensions?screen_dimensions->height:(slot_options?slot_options->thumbnail_height:0));
        if(width<=0 || height<=0) {write_host_log(1,"savess requires positive dimensions");return;}
        if(!retained_screenshot) {
            write_host_log(1,"savess requires a prior takess");return;
        }
        std::string name=file->second;
        if(name.find_last_of('.')==std::string::npos)name+=".png";
        name=resource_key(name);
        const auto picture=retained_screenshot->scale(
            static_cast<unsigned>(width),static_cast<unsigned>(height),layer_scene_policy.render);
        const auto png=encode_slot_png(picture,screenshot_output->store->limits().max_file_bytes);
        const auto output = screenshot_output->name_space.empty() ? name : screenshot_output->name_space + "/" + name;
        screenshot_output->store->replace(output,png);
        // Rev3294 CommandSavess calls CSurfaceManager::DeleteCache(name)
        // after writing. Bridge matches the actual written resource.
        if (surfaces) surfaces->purge_idle_resource(output);
    }
    static int save_memory_method(lua_State* state) {
        auto& self=engine(state);
        self.return_frames.push_back(self.save_slot_memory());
        return push_owned_return(state);
    }
    static int load_memory_method(lua_State* state) {
        auto& self=engine(state);
        if(lua_type(state,2)!=LUA_TSTRING) {
            self.write_direct_lua_log(state,1,"loadFromMemory expects a binary String");return 0;
        }
        // The borrowed Lua string remains rooted by this call's arguments.
        self.load_slot_memory(string_arg(state,2));return 0;
    }
