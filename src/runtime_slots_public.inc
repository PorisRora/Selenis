// SPDX-License-Identifier: GPL-3.0-or-later
// Included after Runtime::Impl is complete.
void RuntimeOptions::set_save_data_path(SaveDataPath selected, bool explicitly_configured) {
    if (!lua_io_store) throw std::invalid_argument("SaveDataPath requires a writable host store");
    if ((story_slots && story_slots->store != lua_io_store)
        || (variable_persistence && variable_persistence->store != lua_io_store)
        || (screenshot_output && screenshot_output->store != lua_io_store))
        throw std::invalid_argument("SaveDataPath must use the same store for all save files");
    if (system_configuration && !startup_metadata) startup_metadata.emplace();
    if (startup_metadata) startup_metadata->save_path = selected.script_path();
    if (story_slots) {
        story_slots->slot_namespace = selected.directory();
        story_slots->selected_directory = explicitly_configured;
    }
    if (screenshot_output) screenshot_output->name_space = selected.directory();
    if (variable_persistence) {
        variable_persistence->fixed_save_path = selected.script_path();
        variable_persistence->native_directory = selected.directory();
    }
    if (explicitly_configured || !save_resource_exists) {
        save_resource_exists = [selected, store = lua_io_store](std::string_view name) {
            const auto mapped = selected.map_script_file(name);
            return store->contains(mapped ? *mapped : selected.file(name));
        };
    }
    lua_system_services.save_data_path = selected;
    host_save_path = std::move(selected);
}

struct Runtime::SlotExecution {
    Runtime& owner;
    explicit SlotExecution(Runtime& value) : owner(value) {
        // The previous outer call has released its real owner leases. Apply
        // their cancellation before any new getter-dependent command or save;
        // allocation remains outside the noexcept retirement destructor.
        if(!owner.slot_execution_depth_ && !owner.slot_retiring_) {
            owner.impl_->require_input_owner();
            owner.impl_->retire_missing_layer_tween_owners();
        }
        ++owner.slot_execution_depth_;
    }
    ~SlotExecution() {
        if(--owner.slot_execution_depth_==0)owner.release_retired_slot_owners();
    }
};
void Runtime::publish_slot_owner(std::unique_ptr<Impl> candidate) {
    if (slot_retiring_) throw std::logic_error("joint owner publication during retired-owner destruction is unsupported");
    auto& old=*impl_;
    if(!candidate || !candidate->restore_preparing || candidate->runtime_owner!=this)
        throw std::invalid_argument("foreign or unprepared joint Runtime owner");
    if (candidate->normal_initialization_owner
        && (!candidate->native_commands.empty() || !candidate->lua_commands.empty()
            || std::any_of(candidate->event_handlers.begin(), candidate->event_handlers.end(),
                           [](const auto& value) { return !value.empty(); })))
        throw std::logic_error("normal owner publication requires an empty registration candidate");
    if(retired_slot_owners_.size()>=32)throw std::length_error("nested slot owner retirement exceeds bound");
    retired_slot_owners_.reserve(retired_slot_owners_.size()+1);
    retired_slot_surfaces_.reserve(retired_slot_surfaces_.size()+retired_slot_owners_.size()+1);
    // All allocation and resource work completed above. This lock/token is
    // acquired last; abandonment has no effects on old worker generations.
    std::optional<SurfaceCache::PreparedOwnerReset> retirement;
    if(old.surfaces)retirement.emplace(old.surfaces->prepare_owner_reset());
    // The candidate VM never ran loader code. Keep the initialized live VM and
    // its stable binding cell; Lua callbacks immediately observe the new owner,
    // including the remainder of the current synchronous load call's chunk.
    lua_close(candidate->lua);candidate->lua=nullptr;
    if (candidate->normal_initialization_owner) {
        candidate->native_commands.swap(old.native_commands);
        candidate->lua_commands.swap(old.lua_commands);
        candidate->event_handlers.swap(old.event_handlers);
    }
    candidate->lua_context=std::move(old.lua_context);
    candidate->lua=old.lua;old.owns_lua=false;
    candidate->log_filter=old.log_filter;candidate->tag_filter=old.tag_filter;candidate->event_filter=old.event_filter;
    candidate->engine_reference=old.engine_reference;
    candidate->host_log_trampoline=old.host_log_trampoline;candidate->log_filter_trampoline=old.log_filter_trampoline;
    candidate->tag_filter_trampoline=old.tag_filter_trampoline;candidate->dispatch_trampoline=old.dispatch_trampoline;
    candidate->pump_trampoline=old.pump_trampoline;candidate->event_filter_trampoline=old.event_filter_trampoline;
    candidate->event_dispatch_trampoline=old.event_dispatch_trampoline;candidate->event_pump_trampoline=old.event_pump_trampoline;
    candidate->frame_trampoline=old.frame_trampoline;candidate->wait_trampoline=old.wait_trampoline;
    candidate->skip_trampoline=old.skip_trampoline;candidate->deferred_replay_trampoline=old.deferred_replay_trampoline;
    candidate->handler_trampoline=old.handler_trampoline;candidate->lua_call_trampoline=old.lua_call_trampoline;
    candidate->png_comment_trampoline=old.png_comment_trampoline;candidate->script_trampoline=old.script_trampoline;
    candidate->script_query_trampoline=old.script_query_trampoline;
    candidate->script_stack_return_trampoline=old.script_stack_return_trampoline;
    candidate->wait_reason_trampoline=old.wait_reason_trampoline;candidate->slider_callback_trampoline=old.slider_callback_trampoline;
    candidate->notification_trampolines=old.notification_trampolines;
    candidate->return_trampolines=old.return_trampolines;
    candidate->resource_io=std::move(old.resource_io);candidate->lua_io_store=std::move(old.lua_io_store);
    candidate->system_services=std::move(old.system_services);candidate->pluto=std::move(old.pluto);
    candidate->variable_persistence=std::move(old.variable_persistence);
    candidate->story_slot_store=std::move(old.story_slot_store);
    candidate->startup_boot_program.swap(old.startup_boot_program);
    candidate->screenshot_output.swap(old.screenshot_output);
    if (!candidate->normal_initialization_owner) {
        candidate->retained_screenshot = std::move(old.retained_screenshot);
        candidate->layer_shaders.swap_programs(old.layer_shaders);
    }
    candidate->running=old.running;
    old.retired=true;old.retire_actual_renderer_generation();
    if(retirement)retirement->commit();
    candidate->restore_preparing=false;candidate->slot_busy=false;
    candidate->lua_context->target=candidate.get();
    impl_.swap(candidate);
    retired_slot_owners_.push_back(std::move(candidate));
}
void Runtime::release_retired_slot_owners() {
    if(slot_execution_depth_ || slot_retiring_)return;
    // Capture destruction may call public Runtime methods. Keep nested calls
    // inside this same retirement boundary until its current containers settle.
    struct RetirementDepth {
        Runtime& owner;
        explicit RetirementDepth(Runtime& value) : owner(value) {
            owner.slot_retiring_=true; ++owner.slot_execution_depth_;
        }
        ~RetirementDepth() { --owner.slot_execution_depth_; owner.slot_retiring_=false; }
    } retirement_depth(*this);
    impl_->retire_layer_event_publications();
    const bool published_owner = !retired_slot_owners_.empty();
    for(auto it=retired_slot_owners_.begin();it!=retired_slot_owners_.end();) {
        (*it)->retire_internal_text_service_leases();
        // The stable Runtime depth, rather than inherited Impl busy flags,
        // owns all outer protected calls. At zero even an intermediate owner
        // from two synchronous loads has no executing stack left.
        (*it)->retire_layer_event_publications();
        (*it)->stop_retired_surface_workers(); // outside publication lock; cancel + join
        // Both domains retain the same actual old services. Surface worker
        // shutdown above still runs before either external-owner continuation.
        if((*it)->has_retained_actual_owners() || (*it)->has_external_text_service_leases()) {++it;continue;}
        if((*it)->surfaces)retired_slot_surfaces_.push_back(std::move((*it)->surfaces));
        it=retired_slot_owners_.erase(it);
    }
    // A successful owner replacement inherits the old protected execution
    // flag. Only that replacement needs release at the outer boundary. An
    // ordinary nested rejection must preserve a provider's execution guard.
    if (published_owner) impl_->running=false;
    for(auto it=retired_slot_surfaces_.begin();it!=retired_slot_surfaces_.end();) {
        const auto state=(*it)->stats();
        if(!state.retired_resources && !state.pending_jobs && !state.decoding_jobs)it=retired_slot_surfaces_.erase(it);
        else ++it;
    }
}
std::string Runtime::save_to_memory() {
    SlotExecution execution(*this);return impl_->save_slot_memory();
}
void Runtime::load_from_memory(std::string_view bytes) {
    SlotExecution execution(*this);
    try {impl_->load_slot_memory(bytes);}
    catch(...){release_retired_slot_owners();throw;}
    release_retired_slot_owners();
}
SlotPublishResult Runtime::save_story(std::string_view name) {
    SlotExecution execution(*this);return impl_->save_slot_disk(name);
}
void Runtime::load_story(std::string_view name) {
    SlotExecution execution(*this);
    try{impl_->load_slot_disk(name);}
    catch(...){release_retired_slot_owners();throw;}
    release_retired_slot_owners();
}
