    bool needs_ordinary_slot_graph() const {
        if (has_bound_animations() || !displayed_animation_properties.empty()) return true;
        std::set<const void*> owners;
        for(const auto& item:layer_property_banks){
            if (item.second.actual_emote()) return true;
            for(const auto& property:{item.second.current(),item.second.next_readonly()})if(property.valid()){const auto value=property.snapshot();
                if(value.node.source_owner || value.surface.source_owner || value.cache.source_owner || value.node.has_intermediate_allocation_state())return true;}
            if(const auto group=item.second.actual_group()){const auto metadata=group->metadata();
                if(metadata.intermediate_enabled || metadata.intermediate_format!=2 || metadata.current_intermediate.availability==LayerSurfaceAvailability::available
                    || metadata.next_intermediate.availability==LayerSurfaceAvailability::available)return true;}
        }
        for(const auto& item:layer_property_banks)if(item.second.has_actual_owner()){
            if(!owners.insert(item.second.actual_identity()).second)return true;
            if(const auto group=item.second.actual_group())for(const auto& property:{item.second.current(),item.second.next_readonly()})
                if(property.group_backlink()!=group)return true;
        }
        for(const auto& item:layer_tween_owners)if(!item.second.expired()
            && !layer_scene.contains(item.first) && (!buffered_layers() || !pending_layer_scene.contains(item.first)))return true;
        return false;
    }
    void capture_ordinary_slot_sources(RuntimeSlotSourceCapture& sources) const {
        std::set<const void*> seen;
        const auto property=[&](const LayerPropertyView& value){if(!value.valid())return;const auto snapshot=value.snapshot();
            sources.reference(snapshot.node.source_owner);sources.reference(snapshot.surface.source_owner);sources.reference(snapshot.cache.source_owner);};
        std::function<void(const std::shared_ptr<LayerOwnedChild>&)> visit;
        visit=[&](const std::shared_ptr<LayerOwnedChild>& owner){if(!owner || !seen.insert(owner->identity()).second)return;
            if(seen.size()>LayerPropertyOwners::maximum_owners)throw std::length_error("slot Source traversal exceeds its actual owner bound");
            for(bool pending:{false,true}){const auto cell=owner->property(pending);property(cell);if(const auto backlink=cell.group_backlink())visit(backlink);}
            if(const auto group=std::dynamic_pointer_cast<LayerGroupOwner>(owner)){const auto metadata=group->metadata();
                sources.reference(metadata.current_intermediate.source_owner);sources.reference(metadata.next_intermediate.source_owner);
                for(bool pending:{false,true})if(const auto gpu=group->intermediate_layer(pending))property(gpu->property(false));
                for(bool pending:{false,true})for(const auto& child:group->named_children(pending))visit(child.second);}
        };
        for(const auto& item:layer_property_banks){
            for(const auto& view:{item.second.current(),item.second.next_readonly()}){
                property(view);
                if(view.valid())if(const auto anim=view.animation_state())
                    for(const auto& entry:anim->read()->frames)if(entry.second && entry.second->owner)visit(entry.second->owner);
            }
            if(item.second.has_actual_owner())visit(item.second.actual_object());
        }
        for(const auto& item:layer_tween_owners)visit(item.second.lock());
        for(const Scene* scene:{&layer_scene,&pending_layer_scene})scene->visit_owned_nodes([&](SceneNodeId id,const SceneNode& node){
            const auto binding=layer_property_banks.find(id);
            // E-mote archive Scenes select the completed bank property above;
            // an older projection retained only by this live Scene is omitted.
            if(binding==layer_property_banks.end() || !binding->second.actual_emote())sources.reference(node.source_owner);
        });
        sources.sealed=true;
    }
    void capture_ordinary_slot_graph(RuntimeSlotState& saved,RuntimeSlotViewPropertyCapture& properties,
            PortableSceneCaptureBindings& scenes,RuntimeSlotSourceCapture& sources) const {
        if(!needs_ordinary_slot_graph() && saved.views.ordinary.sources.empty())return;
        auto& graph=saved.views.ordinary;
        std::vector<std::shared_ptr<LayerOwnedChild>> owners;
        std::vector<std::shared_ptr<LayerGpuOwner>> intermediate_receivers;
        std::vector<std::shared_ptr<LayerAnimationState>> held_animations;
        const auto receiver=[&](const std::shared_ptr<LayerGpuOwner>& gpu)->std::uint32_t {
            if(!gpu)return 0;
            if(gpu->renderer()!=rebuild_options.layer_gpu_renderer)throw std::logic_error("ordinary intermediate receiver uses another GPU service");
            for(std::size_t i=0;i<intermediate_receivers.size();++i)if(intermediate_receivers[i]->identity()==gpu->identity())return static_cast<std::uint32_t>(i+1);
            if(intermediate_receivers.size()>=LayerPropertyOwners::maximum_owners)throw std::length_error("ordinary intermediate receiver catalog exceeds its bound");
            if(sources.charge)sources.charge(4*(sizeof(RuntimeSlotIntermediateReceiver)+sizeof(std::shared_ptr<LayerGpuOwner>)));
            const auto id=static_cast<std::uint32_t>(intermediate_receivers.size()+1);
            intermediate_receivers.push_back(gpu);graph.intermediate_receivers.push_back({id,properties.reference(gpu->property(false))});return id;
        };
        std::function<std::uint32_t(std::shared_ptr<LayerOwnedChild>)> reference;
        reference=[&](std::shared_ptr<LayerOwnedChild> object)->std::uint32_t{
            for(std::size_t i=0;i<owners.size();++i)if(owners[i]->identity()==object->identity())return static_cast<std::uint32_t>(i+1);
            if(owners.size()>=LayerPropertyOwners::maximum_owners)throw std::length_error("ordinary slot owner graph exceeds its actual bound");
            const auto id=static_cast<std::uint32_t>(owners.size()+1);owners.push_back(object);graph.owners.emplace_back();
            RuntimeSlotOrdinaryOwner row;row.id=id;
            const auto group=std::dynamic_pointer_cast<LayerGroupOwner>(object);
            const auto leaf=std::dynamic_pointer_cast<LayerPropertyChild>(object);
            const auto emote=std::dynamic_pointer_cast<LayerEmoteOwner>(object);
            if(!group && !leaf && !emote)throw std::logic_error("ordinary slot owner recipe cannot reconstruct this subtype");
            row.group=bool(group);
            bool mode=false;
            for(const auto& binding:layer_property_banks)if(binding.second.actual_identity()==object->identity()){
                if(mode && row.current_only!=binding.second.current_only())throw std::logic_error("one actual wrapper has inconsistent current-only metadata");
                row.current_only=binding.second.current_only();mode=true;}
            if (emote && !mode)
                throw std::logic_error("held E-mote owner lacks a placed model/player recipe");
            if(!mode)for(const auto& held:layer_tween_owners)if(const auto actual=held.second.lock())if(actual->identity()==object->identity()){
                row.current_only=held.second.current_only;mode=true;break;}
            if(!mode && leaf){row.current_only=leaf->banks().current_only();mode=true;}
            if(!mode)throw std::logic_error("held Group recipe has no actual wrapper selector producer");
            if(group){const auto metadata=group->metadata();if(group->renderer()!=actual_renderer || metadata.wrapped
                || metadata.charset!=static_cast<std::uint32_t>(script_charset))
                    throw std::logic_error("ordinary slot Group services or metadata are outside its selected recipe");
                row.intermediate_format=metadata.intermediate_format;row.intermediate_enabled=metadata.intermediate_enabled;
                row.intermediate={sources.alias(metadata.current_intermediate),sources.alias(metadata.next_intermediate)};
                row.intermediate_receivers={receiver(group->intermediate_layer(false)),receiver(group->intermediate_layer(true))};
                row.shared_children=&group->named_children(false)==&group->named_children(true);
            }else if(leaf){const auto& input=leaf->interaction();row.threshold=input.threshold;row.drag_area=input.drag_area;
                row.surface_width=input.surface_width;row.surface_height=input.surface_height;row.filled_alpha=input.filled_alpha;}
            const auto first=object->property(false),second=object->property(true);
            row.current=properties.reference(first);row.next=properties.reference(second);
            for(const auto& property:{first,second})if(const auto original=property.group_backlink())
                graph.backlinks.emplace(properties.reference(property),reference(original));
            if(group)for(unsigned bank=0;bank<2;++bank)for(const auto& child:group->named_children(bool(bank)))
                row.children[bank].emplace(child.first,reference(child.second));
            graph.owners.at(id-1)=std::move(row);return id;
        };
        const auto capture_animation=[&](const std::shared_ptr<LayerAnimationState>& anim)->std::uint32_t{
            if(!anim)return 0;
            for(std::size_t i=0;i<held_animations.size();++i)if(held_animations[i]==anim)return static_cast<std::uint32_t>(i+1);
            if(held_animations.size()>=AnimeLimits{}.max_animations)throw std::length_error("ordinary bound animation catalog exceeds its bound");
            const auto val=anim->read();
            if(!val || val->frames.empty())throw std::logic_error("ordinary bound animation has an empty table");
            const auto id=static_cast<std::uint32_t>(held_animations.size()+1);
            held_animations.push_back(anim);
            RuntimeSlotBoundAnimation row;row.id=id;
            row.start_ms=val->start_ms;row.frame_time_ms=val->frame_time_ms;row.dirty=val->dirty;
            row.remaining_repeat=val->remaining_repeat;row.cycle=val->cycle;row.completed=val->completed;
            row.last_now=val->last_now;
            row.frames.reserve(val->frames.size());
            for(const auto& entry:val->frames){
                std::uint32_t owner_id=0;
                if(entry.second){
                    if(!entry.second->owner)throw std::logic_error("ordinary bound animation frame lacks its layer owner");
                    owner_id=reference(entry.second->owner);
                }
                row.frames.push_back({entry.first,owner_id});
            }
            if(sources.charge)sources.charge(sizeof(RuntimeSlotBoundAnimation)+row.frames.size()*sizeof(RuntimeSlotBoundAnimationFrame)+sizeof(std::shared_ptr<LayerAnimationState>));
            graph.animations.push_back(std::move(row));
            return id;
        };
        properties.ordinary_group_backlinks=true;properties.ordinary_sources=&sources;
        for(const auto& binding:layer_property_banks){
            if(binding.second.has_actual_owner())graph.placements.emplace(scenes.nodes.at(binding.first),reference(binding.second.actual_object()));
            else for(const auto& property:{binding.second.current(),binding.second.next_readonly()})if(property.valid()){
                const auto value=property.snapshot();
                if(value.animation_state){
                    if(!value.group_backlink.expired() || value.node.source_owner || value.surface.source_owner || value.cache.source_owner)
                        throw std::logic_error("ordinary bound animation property carries conflicting Group/Source state");
                    const auto prop_id=properties.reference(property);
                    const auto anim_id=capture_animation(value.animation_state);
                    if(sources.charge)sources.charge(sizeof(decltype(graph.property_animations)::value_type)+4*sizeof(void*));
                    graph.property_animations.emplace(prop_id,anim_id);
                }else if(value.node.source_owner || value.surface.source_owner || value.cache.source_owner){
                    if(value.node.logical_envelope || !value.group_backlink.expired())
                        throw std::logic_error("standalone Source recipe requires an existing ordinary live property");
                    (void)properties.reference(property);
                }
            }
        }
        for(const auto& view:displayed_animation_properties){
            if(!view.valid() || !view.animation_state())throw std::logic_error("displayed animation lease lost its subtype");
            if(sources.charge)sources.charge(sizeof(RuntimeSlotPropertyId));
            graph.displayed_animations.push_back(properties.reference(view));
        }
        for(const auto& target:layer_tween_owners)if(const auto object=target.second.lock()){
            auto key=scenes.nodes.find(target.first);if(key==scenes.nodes.end())key=scenes.nodes.emplace(target.first,scenes.next_id++).first;
            graph.tween_targets.emplace(key->second,reference(object));
        }
        properties.ordinary_group_backlinks=false;properties.ordinary_sources=nullptr;saved.views.version=4;
    }
    using OrdinarySlotPropertyAliases=std::map<std::pair<PortableSceneNodeId,bool>,LayerPropertyView>;
    using OrdinarySlotEventAliases=std::map<std::pair<PortableSceneNodeId,bool>,std::shared_ptr<LayerEventHolder>>;
    void prepare_ordinary_slot_aliases(const RuntimeSlotState& saved,const PortableSceneBindings& nodes,
            OrdinarySlotPropertyAliases& properties,OrdinarySlotEventAliases& events) {
        if(saved.views.ordinary.owners.empty() && saved.views.ordinary.property_sources.empty() && saved.views.ordinary.property_animations.empty())return;
        std::set<RuntimeSlotPropertyId> selected;
        for(const auto& property:saved.views.ordinary.property_sources)selected.insert(property.first);
        for(const auto& property:saved.views.ordinary.property_animations)selected.insert(property.first);
        for(const auto& owner:saved.views.ordinary.owners){selected.insert(owner.current);selected.insert(owner.next);}
        for(const auto& row:saved.views.properties)if(selected.count(row.id) && !row.live.empty()){
            const auto at=row.live.front();const auto& binding=layer_property_banks.at(nodes.nodes.at(at.node));
            const auto property=at.next?binding.next_readonly():binding.current();
            // The ordinary producer clones EventHolder on a property fork.
            // Shared event identity therefore follows this same property cell;
            // neither import nor a live write may replace its immutable holder.
            const auto holder=property.event_state();
            for(const auto& live:row.live){
                properties.emplace(std::make_pair(live.node,live.next),property);
                events.emplace(std::make_pair(live.node,live.next),holder);
            }
        }
    }
    void restore_ordinary_slot_graph(const RuntimeSlotState& saved,const PortableSceneBindings& nodes,
            RuntimeSlotPreparedViewProperties& properties,const PortableImageBindings& images,
            const RuntimeSlotPreparedSources& sources) {
        const auto& graph=saved.views.ordinary;
        if (graph.owners.empty() && graph.property_sources.empty() && graph.animations.empty()
            && graph.property_animations.empty() && saved.extras.emote_layers.empty()) return;
        auto& factory=actual_layer_factory();
        std::vector<std::optional<ActualLayerBinding>> owners;owners.reserve(graph.owners.size());
        // Constructor registrations stay private; their temporary keys are owner
        // catalog ordinals, never installed Scene identities or scheduler targets.
        for(const auto& row:graph.owners){if(row.group)owners.push_back(factory.allocate_group(row.id,row.current_only).binding());else owners.emplace_back();}
        std::vector<LayerPropertyWrite> source_writes;
        for(const auto& item:graph.property_sources){const auto property=properties.at(item.first);auto value=property.snapshot();
            const auto& recipe=item.second;
            if(recipe.node){value.node.image.reset();value.node.surface_layer_use.reset();value.node.source_owner=sources.at(recipe.node);value.node.surface_format=unsigned(value.node.source_owner->format());}
            value.surface=prepared_runtime_slot_surface(recipe.surface,images,sources);
            value.cache=prepared_runtime_slot_surface(recipe.cache,images,sources);
            // Ordinary derived execution cells are cold; the actual cache alias
            // remains an explicit value until the normal cache producer runs.
            value.node.ordinary_cache=value.node.kind==SceneNodeKind::image?std::make_shared<OrdinaryLayerCacheOwner>():nullptr;
            source_writes.push_back({property,std::move(value)});
        }
        if(!source_writes.empty()){auto edit=layer_property_owners->prepare(std::move(source_writes));if(!layer_property_owners->commit(std::move(edit)))throw std::logic_error("isolated Source alias publication failed");edit.retire();}
        std::vector<LayerPropertyWrite> writes;
        for(const auto& link:graph.backlinks){const auto property=properties.at(link.first);auto value=property.snapshot();value.group_backlink=owners.at(link.second-1)->actual_group();writes.push_back({property,std::move(value)});}
        if(!writes.empty()){auto edit=layer_property_owners->prepare(std::move(writes));if(!layer_property_owners->commit(std::move(edit)))throw std::logic_error("isolated Group backlink publication failed");edit.retire();}
        // Placements identify the actual wrapper. Multiple paths can select one
        // wrapper, so restore its pair of player/property cells only once.
        std::map<std::uint32_t, const RuntimeSlotEmoteLayer*> emote_owners;
        const auto same_bank = [](const RuntimeSlotEmoteBank& a, const RuntimeSlotEmoteBank& b) {
            return std::tie(a.model_key, a.model_digest, a.state, a.width, a.height,
                            a.last_clock_ms, a.revision, a.progress_enabled, a.published)
                == std::tie(b.model_key, b.model_digest, b.state, b.width, b.height,
                            b.last_clock_ms, b.revision, b.progress_enabled, b.published);
        };
        for (const auto& [node, emote] : saved.extras.emote_layers) {
            const auto placement = graph.placements.find(node);
            if (placement == graph.placements.end() || graph.owners.at(placement->second - 1).group)
                throw std::invalid_argument("saved E-mote player lacks an actual ordinary leaf placement");
            const auto added = emote_owners.emplace(placement->second, &emote);
            if (!added.second) {
                const auto& previous = *added.first->second;
                if (!same_bank(previous.current, emote.current) || bool(previous.next) != bool(emote.next)
                    || (emote.next && !same_bank(*previous.next, *emote.next)))
                    throw std::invalid_argument("one placed E-mote wrapper has conflicting players");
            }
        }
        for (const auto& [node, id] : graph.placements)
            if (emote_owners.count(id) && !saved.extras.emote_layers.count(node))
                throw std::invalid_argument("a shared E-mote placement lost its saved model recipe");
        std::set<std::uint32_t> anim_frame_owners;
        for (const auto& anim : graph.animations)
            for (const auto& frame : anim.frames)
                if (frame.owner) anim_frame_owners.insert(frame.owner);
        for (const auto& row : graph.owners) {
            if (row.group) continue;
            const auto current = properties.at(row.current), next = properties.at(row.next);
            const auto emote = emote_owners.find(row.id);
            if (emote == emote_owners.end()) {
                LayerLeafInteraction input{row.threshold,row.drag_area,row.surface_width,row.surface_height,row.filled_alpha};
                owners.at(row.id-1)=factory.isolated_leaf(row.id,current,next,input,row.current_only,anim_frame_owners.count(row.id)!=0).binding();
                continue;
            }
#if SELENIS_HAS_SERICA
            const auto& recipe = *emote->second;
            if (bool(recipe.next) == current.same_owner(next) || (recipe.next && row.current_only))
                throw std::invalid_argument("E-mote player and imported property bank sharing differ");
            if (row.threshold || row.drag_area != std::array<float,4>{} || row.surface_width
                || row.surface_height || row.filled_alpha)
                throw std::invalid_argument("E-mote wrapper has unexpected ordinary leaf interaction values");
            auto surface = restore_slot_emote_bank(recipe.current, current);
            std::optional<std::pair<std::shared_ptr<EmoteSurface>, LayerPropertyView>> pending;
            if (recipe.next) pending.emplace(restore_slot_emote_bank(*recipe.next, next), next);
            owners.at(row.id-1).emplace(LayerEmoteOwner::restore_aliases(layer_property_owners,
                std::move(surface), current, std::move(pending), row.current_only));
#else
            throw std::logic_error("story slot requires the Serica PSB backend");
#endif
        }
        std::vector<std::shared_ptr<LayerGpuOwner>> intermediate_receivers;intermediate_receivers.reserve(graph.intermediate_receivers.size());
        for(const auto& receiver:graph.intermediate_receivers)intermediate_receivers.push_back(factory.isolated_intermediate(properties.at(receiver.property)));
        for(const auto& row:graph.owners)if(row.group){LayerGroupOwner::Children current,next;
            for(const auto& child:row.children[0])current.emplace(child.first,owners.at(child.second-1)->actual_object());
            for(const auto& child:row.children[1])next.emplace(child.first,owners.at(child.second-1)->actual_object());
            const auto group=owners.at(row.id-1)->actual_group();auto metadata=group->metadata();metadata.intermediate_format=row.intermediate_format;metadata.intermediate_enabled=row.intermediate_enabled;
            metadata.current_intermediate=prepared_runtime_slot_surface(row.intermediate[0],images,sources);
            metadata.next_intermediate=prepared_runtime_slot_surface(row.intermediate[1],images,sources);
            std::array<std::shared_ptr<LayerGpuOwner>,2> receivers{};
            for(unsigned bank=0;bank<2;++bank)if(row.intermediate_receivers[bank])receivers[bank]=intermediate_receivers.at(row.intermediate_receivers[bank]-1);
            group->initialize_isolated_aliases(properties.at(row.current),properties.at(row.next),std::move(current),std::move(next),std::move(metadata),row.shared_children,std::move(receivers));
        }
        for(const auto& binding:owners){factory.qualify(*binding);credit_actual_owner(*binding);}
        std::vector<std::shared_ptr<LayerAnimationState>> animations;
        animations.reserve(graph.animations.size());
        for(const auto& row:graph.animations){
            LayerAnimationValue val;
            val.start_ms=row.start_ms;val.frame_time_ms=row.frame_time_ms;val.dirty=row.dirty;
            val.remaining_repeat=row.remaining_repeat;val.cycle=row.cycle;val.completed=row.completed;
            val.last_now=row.last_now;
            for(const auto& frame:row.frames){
                if(!frame.owner)val.frames.emplace(frame.time_ms,nullptr);
                else{
                    auto f=std::make_shared<AnimeFrame>();
                    f->owner=owners.at(frame.owner-1)->actual_object();
                    val.frames.emplace(frame.time_ms,std::move(f));
                }
            }
            auto state=std::make_shared<LayerAnimationState>();
            auto edit=state->prepare_restore(std::move(val));
            if(!state->commit(std::move(edit)))throw std::logic_error("isolated Animation state restore failed");
            edit.retire();
            animations.push_back(std::move(state));
        }
        std::vector<LayerPropertyWrite> anim_writes;
        for(const auto& item:graph.property_animations){
            const auto property=properties.at(item.first);
            auto value=property.snapshot();
            value.animation_state=animations.at(item.second-1);
            const auto expected_dims=bound_animation_key0_dimensions(*value.animation_state->read());
            const auto& cell=saved.views.properties.at(item.first-1);
            for(const auto& at:cell.live){
                const auto& scene=at.next?pending_layer_scene:layer_scene;
                const auto id=nodes.nodes.at(at.node);
                const auto& node=scene.node(id);
                if(!node.logical_envelope || node.logical_envelope->kind!=SceneLogicalEnvelopeKind::anime_key0
                    || node.logical_envelope->objects.size()!=1
                    || node.logical_envelope->objects.front().width!=expected_dims.x
                    || node.logical_envelope->objects.front().height!=expected_dims.y)
                    throw std::invalid_argument("restored bound animation key-zero envelope differs from its frame dimensions");
            }
            anim_writes.push_back({property,std::move(value)});
        }
        if(!anim_writes.empty()){
            auto edit=layer_property_owners->attach_restored_animation(std::move(anim_writes));
            if(!layer_property_owners->commit(std::move(edit)))throw std::logic_error("isolated Animation property publication failed");
            edit.retire();
        }
        displayed_animation_properties.reserve(graph.displayed_animations.size());
        for(const auto prop_id:graph.displayed_animations)displayed_animation_properties.push_back(properties.at(prop_id));
        if(!animations.empty())validate_animation_graph_resources(layer_property_banks,layer_scene,pending_layer_scene);
        for(const auto& at:graph.placements){const auto id=nodes.nodes.at(at.first);auto binding=*owners.at(at.second-1);
            const auto old=layer_property_banks.at(id);
            const auto producer = binding.actual_group() ? OrdinaryLayerProducer::plain_group
                : binding.actual_emote() ? OrdinaryLayerProducer::emote : OrdinaryLayerProducer::image_solid;
            binding.set_producer(producer, old.member_key()); binding.set_deep_domain(true);
            layer_property_banks.at(id)=std::move(binding);
            for(bool pending:{false,true}){auto& scene=pending?pending_layer_scene:layer_scene;if(!scene.contains(id))continue;
                const auto property=pending?layer_property_banks.at(id).next_readonly():layer_property_banks.at(id).current();
                if(!(pending?pending_layer_events:native_layer_events).bind(id,property.event_state()))throw std::logic_error("isolated actual placement event alias failed");}
        }
        for(const auto& target:graph.tween_targets){const auto& binding=*owners.at(target.second-1);
            layer_tween_owners.emplace(nodes.nodes.at(target.first),LayerTweenOwnerLease{binding.actual_object(),binding.current_only()});}
        project_ordinary_property_cells(layer_scene,layer_property_banks,false,
            OrdinaryPropertyProjection::restored_actual_group_aliases);
        if(buffered_layers())project_ordinary_property_cells(pending_layer_scene,layer_property_banks,true,
            OrdinaryPropertyProjection::restored_actual_group_aliases);
    }
