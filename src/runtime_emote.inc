// SPDX-License-Identifier: GPL-3.0-or-later
// These bindings use the enclosing Runtime::Impl scene, property banks and Lua VM.
#if SELENIS_HAS_SERICA
    static std::string emote_request_id(lua_State* state) {
        lua_pushliteral(state, "id");
        lua_rawget(state, 2);
        std::string result;
        if (!lua_isnil(state, -1)) {
            if (lua_type(state, -1) != LUA_TSTRING) throw std::invalid_argument("E-mote id requires a string");
            result.assign(c_string_prefix(string_arg(state, -1)));
        }
        lua_pop(state, 1);
        return result;
    }
    static EmoteLayerRequest parse_create_emote_layer_request(lua_State* state) {
        if (!lua_checkstack(state, 5)) throw std::runtime_error("E-mote request Lua stack limit exceeded");
        EmoteLayerRequest request;
        request.id = emote_request_id(state);
        const auto axis = [&](const char* key) {
            lua_pushstring(state, key);
            lua_rawget(state, 2);
            const auto number = lua_type(state, -1) == LUA_TNUMBER ? lua_tonumber(state, -1) : 0.0;
            lua_pop(state, 1);
            if (!std::isfinite(number) || number < INT32_MIN || number > INT32_MAX)
                throw std::out_of_range("E-mote canvas axis outside int32 range");
            return static_cast<int>(number);
        };
        request.width = axis("width");
        request.height = axis("height");
        lua_pushliteral(state, "progress");
        lua_rawget(state, 2);
        if (lua_isboolean(state, -1)) request.progress = lua_toboolean(state, -1) != 0;
        lua_pop(state, 1);
        lua_pushliteral(state, "files");
        lua_rawget(state, 2);
        if (lua_istable(state, -1)) {
            lua_pushnil(state);
            while (lua_next(state, -2)) {
                if (lua_type(state, -1) == LUA_TSTRING) {
                    if (request.files.size() == kMaxEmoteArchives)
                        throw std::length_error("E-mote files count exceeds limit");
                    request.files.emplace_back(c_string_prefix(string_arg(state, -1)));
                }
                lua_pop(state, 1);
            }
        }
        lua_pop(state, 1);
        return request;
    }
    static int emote_version(lua_State* state) {
        const auto version = PsbEmoteBackend::version;
        lua_pushlstring(state, version.data(), version.size());
        return 1;
    }
    static int create_emote_layer(lua_State* state) {
        auto& self = engine(state);
        if (!lua_istable(state, 2)) {
            self.write_direct_lua_log(state, 1, "createEmoteLayer requires a table");
            return empty_host_object(state);
        }
        auto request = parse_create_emote_layer_request(state);
        if (self.screen_dimensions)
            request.renderer_size = {static_cast<unsigned>(self.screen_dimensions->width),
                                     static_cast<unsigned>(self.screen_dimensions->height)};
        if (request.files.empty()) throw std::invalid_argument("E-mote requires a model file");
        std::vector<std::string> keys;
        keys.reserve(request.files.size());
        for (const auto& file : request.files) {
            const auto key = self.magic_paths.resolve(script_path_utf8(file, self.lua_context->declared_charset));
            if (!key) {
                self.write_host_log(1, "createEmoteLayer model path could not be resolved");
                return empty_host_object(state);
            }
            keys.push_back(*key);
        }
        (void)self.surface_cache();
        std::shared_ptr<EmoteSurface> surface;
        try {
            surface = self.psb_emote.load(*self.resources, keys, request, self.surfaces,
                [clock = self.host] { return static_cast<std::uint32_t>(clock->milliseconds()); },
                self.rebuild_options.psb_frame_renderer);
        } catch (const serica::PsbError& error) {
            if (error.code != serica::PsbErrorCode::unsupported) throw;
            self.write_host_log(1, std::string("E-mote model load for ") + keys.back() + " (" + error.what() + ")");
            return empty_host_object(state);
        }
        if (!surface) {
            self.write_host_log(1, "createEmoteLayer model file was not found");
            return empty_host_object(state);
        }
        if (!self.install_emote_layer(request.id, surface)) return empty_host_object(state);
        self.lua_context->emote_players.push_proxy(state, require_serica_api().borrow(*surface->player()));
        return 1;
    }
    static int get_emote_layer(lua_State* state) {
        auto& self = engine(state);
        if (!lua_istable(state, 2)) {
            self.write_direct_lua_log(state, 1, "getEmoteLayer requires a table");
            return empty_host_object(state);
        }
        lua_pushliteral(state, "next");
        lua_rawget(state, 2);
        const bool pending = lua_isboolean(state, -1) && lua_toboolean(state, -1);
        lua_pop(state, 1);
        auto id = emote_request_id(state);
        const auto entry = id.empty() ? std::optional<LayerTreeEntry>{} : self.layers.lookup(id);
        if (entry) {
            const auto found = self.layer_property_banks.find(entry->id);
            if (found != self.layer_property_banks.end()) if (auto owner = found->second.actual_emote()) {
                auto surface = owner->surface(pending);
                if (auto* player = surface ? surface->player() : nullptr) {
                    self.lua_context->emote_players.push_proxy(state, require_serica_api().borrow(*player));
                    return 1;
                }
            }
        }
        self.write_host_log(1, "getEmoteLayer found no model layer at the requested path");
        return empty_host_object(state);
    }
    RuntimeSlotEmoteBank capture_slot_emote_bank(const std::shared_ptr<EmoteSurface>& surface,const LayerPropertyView& property) const {
        if(!surface || !surface->player())throw std::logic_error("slot E-mote bank has no Player");
        const auto value=property.snapshot();
        if(value.emote_surface!=surface || value.emote_output_published!=bool(surface->source())
            || (surface->source() && value.node.source_owner!=surface->source()))
            throw std::logic_error("slot E-mote Display has no matching completed property publication");
        RuntimeSlotEmoteBank result;
        result.model_key=surface->get_resource_key();result.model_digest=surface->get_model_digest();
        result.library_keys=surface->get_library_keys();
        result.width=surface->width();result.height=surface->height();
        const auto display=surface->display_state();
        result.last_clock_ms=display.last_clock_ms;result.progress_enabled=display.progress_enabled;
        result.revision=surface->revision();result.published=bool(surface->source());
        result.state=require_serica_api().capture(*surface->player());
        if(result.state.size()>(4u<<20))throw std::length_error("slot E-mote bank state exceeds 4 MiB");
        return result;
    }
    std::shared_ptr<EmoteSurface> restore_slot_emote_bank(const RuntimeSlotEmoteBank& saved,
            const LayerPropertyView& property) {
        if(!rebuild_options.enable_psb_emote)throw std::logic_error("slot requires the configured PSB backend");
        EmoteLayerRequest request;request.width=static_cast<int>(saved.width);request.height=static_cast<int>(saved.height);request.progress=saved.progress_enabled;
        (void)surface_cache();
        auto keys=saved.library_keys;
        keys.push_back(saved.model_key);
        auto surface=psb_emote.load(*resources,keys,request,surfaces,
            [clock=host]{return static_cast<std::uint32_t>(clock->milliseconds());},rebuild_options.psb_frame_renderer);
        if(!surface || surface->get_model_digest()!=saved.model_digest)
            throw std::invalid_argument("slot E-mote model identity changed or is unavailable");
        require_serica_api().restore(*surface->player(),saved.state);
        const auto value=property.snapshot();
        SurfaceSource source;
        if(saved.published) {
            source=value.node.source_owner;
            if(!source && value.node.image)source=surfaces->source_for_image(value.node.image);
            if(!source)source=value.surface.source_owner;
            if(!source)throw std::invalid_argument("slot E-mote frame has no restored RGBA Source");
        }
        // A restored model resumes at the current host clock. Time spent in the
        // load/menu operation must not be integrated as model animation time.
        surface->restore_output(std::move(source),
            {saved.progress_enabled,saved.last_clock_ms?static_cast<std::uint32_t>(host->milliseconds()):0u},saved.revision);
        return surface;
    }
    bool install_emote_layer(const std::string& name, const std::shared_ptr<EmoteSurface>& surface) {
        auto bindings = layer_property_banks;
        auto tree = layers;
        auto events = buffered_layers() ? pending_layer_events : native_layer_events;
        auto states = buffered_layers() ? pending_layer_interactions : layer_interactions;
        Scene scene(layer_scene_policy);
        scene.copy_from(buffered_layers() ? pending_layer_scene : layer_scene);
        if (buffered_layers()) refresh_unforked_layers(scene, events, states, tree);
        ScriptTag tag;
        tag.name = "createEmoteLayer";
        tag.parameters.emplace("id", name);
        PreparedLyc prepared;
        std::vector<SceneNodeId> removed;
        if (!install_prepared_layer(tag, std::move(prepared), scene, events, tree, states,
                nullptr, &removed, false, &bindings, surface)) return false;
        std::vector<LayerPropertyView> retired;
        prune_ordinary_property_bindings(bindings, buffered_layers() ? layer_scene : scene, scene, retired);
        auto domain = prepare_actual_domain(bindings, buffered_layers() ? layer_scene : scene, scene,
            buffered_layers() ? native_layer_events : events, events);
        auto properties = prepare_ordinary_property_publication({}, std::move(retired), std::move(domain));
        auto event_publication = prepare_event_publication({&events});
        precheck_ordinary_property_publication(properties);
        commit_ordinary_property_publication(std::move(properties));
        commit_event_publication(std::move(event_publication));
        if (buffered_layers()) {
            pending_layer_scene.swap(scene);
            pending_layer_events.swap(events);
            pending_layer_interactions.swap(states);
            layer_publication_pending = true;
        } else {
            layer_scene.swap(scene);
            native_layer_events.swap(events);
            layer_interactions.swap(states);
            layer_input.erase_nodes(removed);
        }
        layers.swap(tree);
        publish_ordinary_bindings(bindings);
        collect_message_roots();
        return true;
    }
#endif
    static int unavailable_emote_version(lua_State* state) {
        lua_pushliteral(state, "");
        return 1;
    }
    static int unavailable_create_emote_layer(lua_State* state) {
        auto& self = engine(state);
        if (self.bows_serica_create_requested)
            *self.bows_serica_create_requested = true;
        return empty_host_object(state);
    }
    void display_emote_layers(Scene& scene, const LayerInteractionStates& states, bool pending) const {
        if (!rebuild_options.enable_psb_emote) return;
        for (const auto& binding : layer_property_banks) {
            auto owner = binding.second.actual_emote();
            if (!owner || !layer_call_alpha(scene, states, binding.first, true)) continue;
            auto retired = owner->display(pending, [&](const SceneNode& output) {
                auto frame = output;
                const auto placed = scene.node(binding.first).properties;
                frame.properties.z = placed.z;
                frame.properties.sibling_name = placed.sibling_name;
                frame.properties.sibling_kind = placed.sibling_kind;
                scene.publish_emote_frame(binding.first, std::move(frame));
            });
            retired.retire();
        }
    }
