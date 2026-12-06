// SPDX-License-Identifier: GPL-3.0-or-later
#include "capture_sampling.hpp"
#include "decimal_chars.hpp"
#include "video_resource_decoder.hpp"
#include "selenis/command_policy.hpp"
#include "selenis/runtime.hpp"
#include "selenis/serica_feature.hpp"
#include "selenis/layer_group_owner.hpp"
#include "selenis/layer_matrix_cache.hpp"
#include "selenis/ordinary_layer_cache.hpp"
#include "selenis/actual_layer_factory.hpp"
#include "selenis/actual_layer_retirements.hpp"
#include "selenis/actual_group_consumers.hpp"
#include "selenis/actual_group_warm_outputs.hpp"
#include "selenis/layer_pixel_edit.hpp"
#include "selenis/resource_file.hpp"
#include "selenis/script_resume.hpp"
#include "selenis/encoding.hpp"
#include "selenis/png_comments.hpp"
#include "selenis/magic_paths.hpp"
#include "selenis/sound_resources.hpp"
#if SELENIS_HAS_SERICA
#include "selenis/psb_host.hpp"
#include "serica/psb_document.hpp"
#include "serica_api.hpp"
#include "lua_emote_player.hpp"
#endif
#include "lua_load_checkpoint.hpp"
#include "selenis/expressions.hpp"
#include "selenis/automode_events.hpp"
#include "selenis/variable_commands.hpp"
#include "selenis/key_input.hpp"
#include "selenis/debug_skip.hpp"
#include "selenis/lua_resource_io.hpp"
#include "selenis/hlsl_compiler.hpp"
#include "selenis/lifecycle_commands.hpp"
#include "selenis/audio_wave_formats.hpp"
#include "selenis/audio_vorbis.hpp"
#include "selenis/read_tracking.hpp"
#include "selenis/conditional_commands.hpp"
#include "selenis/exec_commands.hpp"
#include "selenis/stop_commands.hpp"
#include "selenis/wait_commands.hpp"
#include "selenis/mouse_commands.hpp"
#include "selenis/layer_input.hpp"
#include "selenis/layer_event_registry.hpp"
#include "selenis/layer_hit.hpp"
#include "selenis/layer_transform.hpp"
#include "selenis/layer_property_owner.hpp"
#include "selenis/layer_timeline.hpp"
#include "selenis/sound_command.hpp"
#include "selenis/ui_slider.hpp"
#include "selenis/input_ui_commands.hpp"
#include "variant_numeric.hpp"
#include "layer_interaction_states.hpp"
#include "scene_node_state.hpp"
#include "selenis/default_sound_commands.hpp"
#include "selenis/text_marker.hpp"
#include "selenis/deferred_events.hpp"
#include "selenis/resource_file_service.hpp"
#include "script_text.hpp"
#include "scene_transition.hpp"
#include "resource_stream.hpp"
#include "selenis/cpu_renderer.hpp"
#include "selenis/slot_images.hpp"
#include "selenis/portable_layer_tree.hpp"
#include "selenis/native_bow_serializer.hpp"
#ifdef SELENIS_FREETYPE
#include "selenis/freetype_font.hpp"
#endif
extern "C" {
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
int selenis_open_traceback(lua_State*);
}
#include <chrono>
#include <charconv>
#include <cmath>
#include <algorithm>
#include <cfenv>
#include <array>
#include <cstdio>
#include <exception>
#include <limits>
#include <list>
#include <initializer_list>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <cstring>
#ifndef _WIN32
#include <time.h>
#endif

namespace selenis {
struct RuntimeTextAccess {
    static TextLayersRollback prepare_rollback(const TextLayers& text, const ScriptTag& tag) {
        return text.stage_rollback_for(&tag);
    }
    static TextMessageIdentity ensure_message(TextLayers& text, std::string_view name) {
        return text.ensure_message(name);
    }
    static TextCommandEffects apply(TextLayers& text, const ScriptTag& tag,
                                    TextCommandOptions options, TextLayersRollback& undo) {
        return text.apply_with_rollback(tag, options, &undo);
    }
};
void HeadlessHost::set_input(InputSnapshot value) {
    validate_input(value);
    input_ = std::move(value);
}
std::uint64_t SystemHost::milliseconds() const {
#ifdef CLOCK_MONOTONIC_RAW
    timespec point{};
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &point) != 0)
        throw std::runtime_error("CLOCK_MONOTONIC_RAW failed");
    return static_cast<std::uint64_t>(point.tv_sec) * 1000
        + static_cast<std::uint64_t>(point.tv_nsec) / 1000000;
#else
    // Other platforms need their own identity-scoped official clock validation.
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
}
namespace {
std::shared_ptr<ResourceFileService> runtime_resources(std::shared_ptr<const Resources> mounted,
        const std::shared_ptr<IsolatedFileStore>& store) {
    if (!mounted) mounted = std::make_shared<MemoryResources>();
    return std::make_shared<ResourceFileService>(std::move(mounted), store);
}
// Fixed Rev3294 CommandTrans returns with the Stage transition active while
// the calling Lua function keeps executing tags; Stage::Render re-renders a
// changed next tree into the transition target. Chgmsg, ChgmsgClose, Scein
// and Sceout read no transition state, and the owned per-frame next refresh
// and unlayered message overlay consume their effects. Other text commands
// keep the project restriction until an actual consumer is verified.
bool transition_message_selection(std::string_view name) noexcept {
    return name == "chgmsg" || name == "/chgmsg" || name == "scein" || name == "sceout";
}
}
struct RuntimeScriptCheckpoint::Data {
    std::shared_ptr<const int> owner;
    ScriptCheckpoint script;
    VariableStore variables;
    bool click_waiting = false;
    std::int32_t debug_skip_target = 0;
    SkipCommandState skip;
    AutomodeCommandState automode;
    AutosavePolicy autosave;
    bool backlog_menu_allowed = false;
    std::int32_t mouse_autohide = 0;
    bool hide_allowed = false, rclick_allowed = false;
};
struct RuntimePlaybackCheckpoint::Data {
    RuntimeScriptCheckpoint script;
    AudioCheckpoint audio;
    RandomGenerator random;
    AudioFades fades;
};
class RuntimeResidentAccess {
public:
    static std::shared_ptr<const ScriptResidentActivity> make(ScriptResidentKind kind,
        std::int32_t previous, std::optional<std::uint32_t> clock, bool hold) {
        if ((kind != ScriptResidentKind::hide && kind != ScriptResidentKind::backlog)
            || (previous != 0 && previous != 1 && previous != 3 && previous != 4))
            throw std::invalid_argument("invalid Runtime resident activity producer");
        return std::shared_ptr<const ScriptResidentActivity>(
            new ScriptResidentActivity(kind, previous, clock, hold));
    }
    static void attach(ScriptScheduler& script,
        const std::shared_ptr<const ScriptResidentActivity>& activity) noexcept {
        // The caller publishes matching status5/6 using the existing actual Enter.
        const auto status = activity && activity->kind()==ScriptResidentKind::hide ? 5 : 6;
        const std::weak_ptr<const ScriptResidentActivity> empty;
        const bool carries=script.resident_.owner_before(empty) || empty.owner_before(script.resident_);
        if (!activity || !script.started_ || script.status_ != status || carries) std::terminate();
        script.resident_ = activity;
    }
    static std::shared_ptr<const ScriptResidentActivity> live(const ScriptScheduler& script) noexcept {
        return script.resident_.lock();
    }
    static PortableScriptResidentCapture capture(
        const std::shared_ptr<const ScriptResidentActivity>& activity, std::uint32_t id) {
        if (!activity || id != 1) throw std::invalid_argument("unqualified Runtime resident capture");
        PortableScriptResidentCapture result;
        result.activity_=activity;
        result.values_.value_=PortableScriptResidentValue{id,activity->kind(),
            activity->previous_status(),activity->entry_clock(),activity->previous_touch_hold()};
        return result;
    }
    static PortableScriptResidentBindings prepared(
        const std::shared_ptr<const ScriptResidentActivity>& activity, std::uint32_t id) {
        if (!activity || id != 1) throw std::invalid_argument("unqualified Runtime resident import");
        PortableScriptResidentBindings result;result.activity_=activity;result.id_=id;return result;
    }
};

#include "runtime_ordinary_source_capture_prepare.inc"
#include "runtime_resident_property_capture_prepare.inc"
#include "runtime_resident_views_capture_prepare.inc"

struct Runtime::Impl {
    static constexpr const char* engine_type = "Selenis.Engine";
    struct LuaContext {
        explicit LuaContext(Impl* value) : target(value) {}
        Impl* target;
        EngineCharset declared_charset=EngineCharset::utf8;
        std::map<int,EngineCharset> callback_charsets;
#if SELENIS_HAS_SERICA
        LuaEmotePlayer emote_players;
#endif
    };
    struct LuaCharsetScope {
        LuaContext& context;
        EngineCharset previous;
        LuaCharsetScope(LuaContext& value,EngineCharset selected)
            :context(value),previous(value.declared_charset) {
            context.declared_charset=engine_charset(static_cast<std::int32_t>(selected));
        }
        ~LuaCharsetScope(){context.declared_charset=previous;}
    };
    Runtime* runtime_owner = nullptr;
    RuntimeOptions rebuild_options;
    std::shared_ptr<const Resources> mounted_resources;
    std::unique_ptr<LuaContext> lua_context = std::make_unique<LuaContext>(this);
    bool owns_lua = true, retired = false, restore_preparing = false, slot_busy = false, slot_reconstruction = false;
    std::optional<RuntimeSlotOptions> slot_options;
    std::unique_ptr<StorySlotStore> story_slot_store;
    std::optional<ScreenshotOutput> screenshot_output;
    struct RetainedScreenshot {
        explicit RetainedScreenshot(StageFrameCapture capture)
            : captured{capture.frame.width, capture.frame.height, std::move(capture.frame.pixels)},
              anchor_x(capture.anchor_x), anchor_y(capture.anchor_y) {}
        std::size_t byte_capacity() const noexcept { return captured.pixels.capacity(); }
        RgbaImage scale(unsigned width, unsigned height, RenderLimits limits) const {
            return scale_associated_capture(captured, anchor_x, anchor_y, width, height, limits);
        }
    private:
        RgbaImage captured;
        float anchor_x;
        float anchor_y;
    };
    std::optional<RetainedScreenshot> retained_screenshot;
    std::uint64_t slot_capture_sequence = 0;
    InputSnapshot slot_input_baseline;
    bool slot_input_baseline_active = false;
    std::shared_ptr<Host> host;
    std::shared_ptr<ResourceFileService> resources;
    EngineCharset script_charset = EngineCharset::utf8;
    std::string startup_boot_program;
    bool normal_initialization_owner = false;
    std::optional<IetParser> native_iet_parser;
    SurfaceLimits surface_limits;
    const std::size_t idle_file_pixel_budget;
    const IdentifierPolicy asb_identifier_policy;
    mutable std::shared_ptr<SurfaceCache> surfaces;
    const std::thread::id surface_owner = std::this_thread::get_id();
    KeyInputQueue key_input;
    InputController input_controller;
    bool key_input_used = false, key_input_phase_ready = false;
    // Only a touch-triggered handler that actually issued the zero timer can
    // retain its hovered target. This record never enters a slot or a script tag.
    struct TouchRelease {
        struct Target {
            std::weak_ptr<LayerEventHolder> holder;
            std::weak_ptr<const OwnedLayerListener> rollout;
        };
        std::map<SceneNodeId, Target> targets;
        std::optional<std::size_t> queued_wait;
        std::optional<std::uint32_t> deadline;
        bool consuming_wait = false;
        bool held = false;
    } touch_release;
    key_events::OwnedKeyEvents key_events;
    OwnedModeEvents mode_events;
    OwnedWindowEvents window_events;
    WindowNotificationProfile window_notification_profile;
#ifdef SELENIS_FREETYPE
    std::unique_ptr<FreeTypeFont> resource_fonts;
#endif
    // One publication authority per actual Runtime owner. Rebuilt owners receive
    // a fresh authority token; numeric generations are not global handles.
    std::shared_ptr<LayerPropertyOwners> layer_property_owners = std::make_shared<LayerPropertyOwners>(1);
    BacklogTextTemplate history_text_template; // Retains actual configured layout/font services for private history owners.
    std::shared_ptr<TextLayers> primary_text_owner; // Actual container lease, including whole-owner retirement.
    TextLayers& text_layers; // Existing serial paths reference that same actual container.
    Scene layer_scene;
    Scene pending_layer_scene;
    SceneLimits layer_scene_policy;
    mutable std::unique_ptr<SceneRasterCache> current_raster_cache, next_raster_cache;
    LayerInput layer_input{layer_scene};
    LayerEventRegistry native_layer_events;
    LayerEventRegistry pending_layer_events;
    std::vector<LayerEventRegistryEdit> retired_event_publications;
    std::size_t retired_event_publication_bytes = 0;
    // The interaction banks are value snapshots. An absent binding is common
    // and carries no program, ordered constants or texture leases to copy.
    struct InteractionShader {
        std::optional<LayerShaderBinding> binding;
        const LayerShaderBinding& read() const noexcept {
            static const LayerShaderBinding empty;
            return binding ? *binding : empty;
        }
        InteractionShader& operator=(LayerShaderBinding value) {
            if (value.shader.empty() && value.constants.empty() && value.textures.empty()) binding.reset();
            else binding=std::move(value);
            return *this;
        }
    };
    struct LayerInteraction {
        std::uint32_t threshold = 0;
        std::int32_t color_multiply = 0xffffff;
        std::array<float, 4> drag_area{};
        unsigned surface_width = 0, surface_height = 0;
        std::optional<std::uint8_t> filled_alpha;
        float fade_alpha = 1; // CommandLyprop alpha, shared by this wrapper's banks; tween setters do not write it.
        LayerTransformState transform;
        InteractionShader shader;
    };
    using LayerInteractionStates = detail::LayerInteractionStates<LayerInteraction>;
    struct InteractionPlacement {
        LayerInteractionStates values;
        std::vector<LayerInteraction> retired;
        bool local = false;

        void prepare(const LayerInteractionStates& live, const std::vector<SceneNodeId>& removed) {
            if (!local) return;
            if (live.can_place(values, removed)) {
                retired.reserve(removed.size());
                return;
            }
            auto replacement = live;
            for (const auto id : removed) replacement.erase(id);
            for (auto& row : values) replacement[row.first] = std::move(row.second);
            values.swap(replacement);
            local = false;
        }
        void commit(LayerInteractionStates& live, const std::vector<SceneNodeId>& removed) noexcept {
            if (local) live.place(values, removed, retired);
            else live.swap(values);
        }
    };

    static bool same_plain_interaction(const LayerInteraction& a, const LayerInteraction& b) noexcept {
        if (a.shader.binding || b.shader.binding) return false;
        const auto& left = a.transform;
        const auto& right = b.transform;
        const auto same_point = [](Point x, Point y) {
            return detail::same_scene_double(x.x, y.x) && detail::same_scene_double(x.y, y.y);
        };
        return a.threshold == b.threshold && a.color_multiply == b.color_multiply
            && a.surface_width == b.surface_width && a.surface_height == b.surface_height
            && a.filled_alpha == b.filled_alpha
            && std::memcmp(&a.fade_alpha, &b.fade_alpha, sizeof(float)) == 0
            && std::memcmp(a.drag_area.data(), b.drag_area.data(), sizeof(float) * a.drag_area.size()) == 0
            && same_point(left.position, right.position) && same_point(left.anchor, right.anchor)
            && same_point(left.scale, right.scale)
            && std::memcmp(&left.rotation_degrees, &right.rotation_degrees, sizeof(float)) == 0
            && left.reverse_x == right.reverse_x && left.reverse_y == right.reverse_y;
    }
    LayerInteractionStates layer_interactions;
    LayerInteractionStates pending_layer_interactions;
    std::map<SceneNodeId, TextOwnerId> message_roots;
    // A Scene identity owns the two real images and its drag/value consumer.
    // Current, pending and retained glyph trees may all lease an old identity.
    std::map<SceneNodeId, std::shared_ptr<UiSlider>> sliders;
    // Project Lua hooks belong to actual slider identities, not reusable names.
    std::map<SceneNodeId, int> slider_callbacks;
    struct SliderCallbackFrame { int reference = LUA_NOREF; std::int32_t value = 0; };
    std::vector<SliderCallbackFrame> slider_callback_frames;
    int slider_callback_trampoline = LUA_NOREF;
    struct MessagePresentation { SceneProperties properties; LayerTransformState transform; };
    std::map<TextOwnerId, MessagePresentation> message_presentations;
    std::set<SceneNodeId> forked_layer_states;
    mutable LayerEventRegistry::RefreshBindings refresh_bindings;
    using OrdinaryPropertyBindings = ActualLayerEntries;
    OrdinaryPropertyBindings layer_property_banks;
    struct OrdinaryEventQualificationKey {
        OwnedMetadataVersion current_scene,next_scene,properties,current_events,next_events;
        bool buffered = false;
        bool cacheable() const noexcept {
            return current_scene.cacheable() && properties.cacheable() && current_events.cacheable()
                && (!buffered || (next_scene.cacheable() && next_events.cacheable()));
        }
        bool same_as(const OrdinaryEventQualificationKey& other) const noexcept {
            return buffered==other.buffered && current_scene.same_as(other.current_scene)
                && properties.same_as(other.properties) && current_events.same_as(other.current_events)
                && (!buffered || (next_scene.same_as(other.next_scene) && next_events.same_as(other.next_events)));
        }
    };
    struct OrdinaryEventQualification {
        OrdinaryEventQualificationKey key;
        bool valid = false, unforked_refresh = false;
        bool has_actual_group = false, reusable_raw_projection = false;
        // A receipt owns no layer. Larger externally selectable rosters use
        // the full ordered comparison on every event.
        std::array<SceneNodeId,8> external{};
        std::size_t external_count=0;
        bool matches(const OrdinaryEventQualificationKey& selected) const noexcept {
            return valid && key.same_as(selected);
        }
        void clear() noexcept {
            valid=false;unforked_refresh=false;has_actual_group=false;reusable_raw_projection=false;
            external_count=0;key={};
        }
        void remember(OrdinaryEventQualificationKey selected,bool refresh) noexcept {
            clear();
            if (selected.cacheable()) { key=std::move(selected);valid=true;unforked_refresh=refresh; }
        }
    } ordinary_event_qualification;

    OrdinaryEventQualificationKey ordinary_event_key() const noexcept {
        return {layer_scene.owned_node_version(), pending_layer_scene.owned_node_version(),
            layer_property_owners->owned_value_version(), native_layer_events.binding_version(),
            pending_layer_events.binding_version(), buffered_layers()};
    }
    void reuse_ordinary_event_projection(OrdinaryEventQualification previous) noexcept {
        // A local NEXT edit preserves the binding checks, not the equality of
        // CURRENT and NEXT geometry required by a subsequent group event.
        auto key = ordinary_event_key();
        if (!key.cacheable()) return;
        previous.key = std::move(key);
        previous.unforked_refresh = false;
        ordinary_event_qualification = std::move(previous);
    }
    std::optional<OrdinaryEventQualification> projection_before_local_property(SceneNodeId id) const {
        if (!ordinary_event_qualification.matches(ordinary_event_key()) || layer_scene.contains(id)) return {};
        const auto found = layer_property_banks.find(id);
        if (found == layer_property_banks.end()) return {};
        const auto& binding = found->second;
        if (binding.has_actual_owner() || binding.current_only()
            || binding.producer() == OrdinaryLayerProducer::coordinator) return {};
        if (!binding.distinct()) {
            // NEXT's first writable selection copies CURRENT's property. An
            // opaque listener or animation may execute embedding code on copy.
            const auto* value = binding.current().value_readonly();
            if (!value || value->animation_state || value->emote_surface || !value->event_state) return {};
            const auto event = value->event_state->read();
            for (const auto& listener : event->callbacks)
                if (listener && listener->callback) return {};
        }
        return ordinary_event_qualification;
    }
    // Binding/fork rosters and legacy writable selectors are Runtime-owned.
    // These shared mutation points invalidate only pure comparison results.
    void publish_ordinary_bindings(OrdinaryPropertyBindings& candidate) noexcept {
        ordinary_event_qualification.clear();layer_property_banks.swap(candidate);
    }
    void publish_ordinary_forks(std::set<SceneNodeId>& candidate) noexcept {
        ordinary_event_qualification.clear();forked_layer_states.swap(candidate);
    }
    template<class Key> auto erase_ordinary_fork(Key key) {
        ordinary_event_qualification.clear();return forked_layer_states.erase(key);
    }
    void clear_ordinary_forks() noexcept {
        ordinary_event_qualification.clear();forked_layer_states.clear();
    }

    // G03/held getters use this actual installation-time bank table. There is
    // no SceneId animation registry and no read-triggered owner construction.
    LayerPropertyView ordinary_property_view(SceneNodeId id,bool next=false) const {
        const auto bound=layer_property_banks.find(id);
        if (bound==layer_property_banks.end())
            throw std::logic_error("ordinary property requires an actual installation-time binding");
        const auto owner=next && buffered_layers() ? bound->second.next_readonly() : bound->second.current();
        if (!owner.valid())
            throw std::logic_error("selected property is unavailable after failed copying");
        if (!layer_property_owners->owns(owner))
            throw std::logic_error("property belongs to a retired Runtime generation");
        return owner;
    }
    std::optional<LayerPropertyView> ordinary_layer_property_view(std::string_view name,bool next=false) const {
        const bool pending=next && buffered_layers();
        const auto& tree=pending || !buffered_layers() ? layers : current_layers;
        const auto target=tree.lookup(name);
        if (!target) return {};
        const auto& scene=pending ? pending_layer_scene : layer_scene;
        if (!scene.contains(target->id)) return {};
        if (message_roots.count(target->id) || sliders.count(target->id) || backlog_roots.count(target->id)
            || video_layers.count(target->id))
            throw std::logic_error("specialized property requires its actual subtype binding");
        return ordinary_property_view(target->id,next);
    }
    LayerPropertyView writable_ordinary_next(SceneNodeId id) {
        ordinary_event_qualification.clear();
        const auto bound=layer_property_banks.find(id);
        if (bound==layer_property_banks.end())
            throw std::logic_error("ordinary writable property binding is absent");
        // LIVE next index is selected before copy_property can throw. The
        // resulting missing selection is not rolled back or repaired on read.
        auto owner=bound->second.next_writable(*layer_property_owners);
        if (!owner.valid())
            throw std::logic_error("selected next property is unavailable after failed copying");
        return owner;
    }
    std::vector<LayerPropertyEdit> retired_layer_property_edits;
    std::vector<LayerPropertyView> retired_layer_property_views;

    struct ActualDomainEdit;
    struct OrdinaryPropertyPublication {
        std::optional<LayerPropertyEdit> edit;
        std::vector<LayerPropertyView> retired;
        std::unique_ptr<ActualDomainEdit> domain;
    };
    static LayerPropertyValue ordinary_property_value(const SceneNode& node,
            const LayerInteraction& state, std::shared_ptr<LayerEventHolder> events,
            const LayerPropertyView& previous = {}) {
        auto value = previous.valid() ? previous.snapshot() : LayerPropertyValue{};
        const bool source_changed = value.node.kind != node.kind
            || value.node.image != node.image || value.node.source_owner != node.source_owner;
        value.node = node;
        value.transform = state.transform;
        value.shader = state.shader.read();
        value.color_multiply = static_cast<std::uint32_t>(state.color_multiply);
        value.event_state = std::move(events);
        // Project the actual Scene producer. SourceOwner is an existing mutable
        // owner; legacy immutable pixels are a lease, never converted to one.
        if (node.kind == SceneNodeKind::image) {
            value.surface = {LayerSurfaceAvailability::available,{}, {}};
            if (node.source_owner) value.surface.source_owner=node.source_owner;
            else value.surface.image=node.image;
        } else if (source_changed || !previous.valid()) value.surface={};
        if (source_changed) value.cache=node.kind==SceneNodeKind::image
            ? LayerSurfaceAlias{LayerSurfaceAvailability::absent,{},{}} : LayerSurfaceAlias{};
        // Actual SetSurface calls prepare_layer_property_surface separately;
        // scalar projection must never clear its mask/intermediate/clip state.
        // Animation and Group aliases remain the previous real producer cells.
        return value;
    }
    LayerPropertyView create_ordinary_property(OrdinaryPropertyBindings& bindings,
            SceneNodeId id, const SceneNode& node, const LayerInteraction& state,
            LayerEventRegistry& events,OrdinaryLayerProducer producer=OrdinaryLayerProducer::coordinator,
            std::string member_key={}) {
        if (bindings.count(id)) throw std::logic_error("duplicate property identity binding");
        auto owner = layer_property_owners->create(ordinary_property_value(node,state,{}));
        if (!events.bind(id,owner.event_state()))
            throw std::length_error("actual property event binding was refused");
        bindings.emplace(id,ActualLayerBinding(LayerPropertyBanks(owner,!buffered_layers()),producer,std::move(member_key)));
        return owner;
    }
    void append_ordinary_property_write(std::vector<LayerPropertyWrite>& writes,
            LayerPropertyView owner, const SceneNode& node, const LayerInteraction& state,
            const LayerEventRegistry& events, SceneNodeId id) {
        if (!owner.valid() || !layer_property_owners->owns(owner))
            throw std::logic_error("ordinary property write has no current generation binding");
        const auto holder = events.holder(id);
        if (!holder || holder != owner.event_state())
            throw std::logic_error("Scene/event candidate is not bound to its actual property holder");
        if (std::any_of(writes.begin(),writes.end(),[&](const auto& write){return write.owner.same_owner(owner);}))
            throw std::logic_error("shared property must be evaluated once before dual-bank projection");
        writes.push_back({owner,ordinary_property_value(node,state,holder,owner)});
    }
    enum class OrdinaryPropertyProjection { publication_cells, restored_actual_group_aliases };
    // Both catalogues visit ascending logical IDs. This join stays pure: no
    // Scene/binding edit, retained borrowed reference or foreign callback.
    template<class Visitor>
    static void visit_bound_scene_nodes(const Scene& scene,const OrdinaryPropertyBindings& bindings,
            Visitor&& visitor) {
        auto selected=bindings.begin();
        scene.visit_owned_nodes([&](SceneNodeId id,const SceneNode& node) {
            while(selected!=bindings.end() && selected->first<id)++selected;
            if(selected!=bindings.end() && selected->first==id)visitor(*selected,node);
        });
    }
    bool retained_publication_cells_match(const Scene& scene, const OrdinaryEventQualification& qualified) const {
        for (std::size_t i = 0; i < qualified.external_count; ++i) {
            const auto id = qualified.external[i];
            if (!scene.contains(id)) continue;
            const auto binding = layer_property_banks.find(id);
            if (binding == layer_property_banks.end()) return false;
            if (binding->second.producer() == OrdinaryLayerProducer::coordinator) continue;
            bool current = false;
            binding->second.inspect_selected_property(true, [&](const LayerPropertyView& owner) {
                const auto* value = owner.value_readonly();
                if (!value || !layer_property_owners->owns(owner)) return;
                if (value->emote_surface && !value->emote_output_published
                    && value->node.kind != SceneNodeKind::emote_pending) return;
                const auto& node = scene.node_readonly(id);
                current = node.matrix_cache == value->node.matrix_cache
                    && node.ordinary_cache == value->node.ordinary_cache
                    && node.ordinary_mask_transition == value->node.ordinary_mask_transition;
            });
            if (!current) return false;
        }
        return true;
    }
    void project_ordinary_property_cells(Scene& scene,const OrdinaryPropertyBindings& bindings,bool pending,
            OrdinaryPropertyProjection mode=OrdinaryPropertyProjection::publication_cells,
            const OrdinaryEventQualification* qualified_raw=nullptr) const {
        struct Projection {
            SceneNodeId id;
            LayerPropertyView property;
            std::shared_ptr<SceneIntermediateAllocationState> allocation;
        };
        std::vector<Projection> changed;
        const auto project=[&](const auto& entry,const SceneNode& node) {
            if (entry.second.producer()==OrdinaryLayerProducer::coordinator) return;
            entry.second.inspect_selected_property(pending && buffered_layers(),[&](const LayerPropertyView& owner) {
            const auto* value=owner.value_readonly();
            if (!value || !layer_property_owners->owns(owner))
                throw std::logic_error("ordinary Scene projection has no selected property owner");
            if (value->emote_surface && !value->emote_output_published && value->node.kind != SceneNodeKind::emote_pending)
                throw std::logic_error("cloned E-mote layer needs its first explicit Display publication");
            auto allocation=node.intermediate_allocation;
            if (mode==OrdinaryPropertyProjection::restored_actual_group_aliases && entry.second.actual_group()) {
                actual_factory->qualify(entry.second);
                const auto original=value->group_backlink.lock();
                if (!original || original->renderer()!=actual_renderer || node.kind!=SceneNodeKind::group
                    || value->node.kind!=SceneNodeKind::group || !value->node.intermediate_allocation
                    || value->node.has_intermediate_allocation_state())
                    throw std::logic_error("restored Group render alias lacks its qualified cold property owner");
                // The import reconstructed this exact property/backlink graph.
                // Rejoin its cold bookkeeping cell, never a serialized hot output
                // or a name/pixel-equality inference across unrelated Groups.
                allocation=value->node.intermediate_allocation;
            }
            if (node.matrix_cache!=value->node.matrix_cache || node.ordinary_cache!=value->node.ordinary_cache
                || node.ordinary_mask_transition!=value->node.ordinary_mask_transition
                || node.intermediate_allocation!=allocation)
                changed.push_back({entry.first,owner,std::move(allocation)});
            });
        };
        if (qualified_raw) {
            // Raw rows retained their checked publication cells. External
            // actual owners can select new values and still project in ID order.
            for (std::size_t i=0;i<qualified_raw->external_count;++i) {
                const auto id=qualified_raw->external[i];
                if (scene.contains(id)) project(*bindings.find(id),scene.node_readonly(id));
            }
        } else visit_bound_scene_nodes(scene,bindings,project);
        if (changed.empty()) return;
        if (mode==OrdinaryPropertyProjection::publication_cells) {
            std::vector<SceneNodeUpdate> updates;
            updates.reserve(changed.size());
            bool compatible=true;
            for (const auto& projection:changed) {
                auto node=scene.node(projection.id);
                const auto& value=*projection.property.value_readonly();
                // update inherits absent cells; explicit alias clearing must
                // retain the exact replacement path below instead.
                if (!value.node.matrix_cache
                    || (node.kind==SceneNodeKind::image && !value.node.ordinary_cache)
                    || (node.kind!=SceneNodeKind::image && value.node.ordinary_cache)
                    || (!value.node.ordinary_mask_transition && node.ordinary_mask_transition)) {
                    compatible=false;break;
                }
                node.matrix_cache=value.node.matrix_cache;
                node.ordinary_cache=value.node.ordinary_cache;
                node.ordinary_mask_transition=value.node.ordinary_mask_transition;
                node.intermediate_allocation=projection.allocation;
                updates.push_back({projection.id,std::move(node)});
            }
            if (compatible) {
                auto edit=scene.stage_updates(updates);
                if (!scene.commit_edit(std::move(edit)))
                    throw std::logic_error("ordinary Scene publication-cell candidate became stale");
                return;
            }
        }
        // Preserve this Scene's topology and ordering. Ordinary publication
        // also preserves placement allocations; only explicit isolated import
        // may rejoin the qualified cold Group alias above. The snapshot supplies
        // sequence metadata only, never copied render cells.
        auto checkpoint=scene.export_checkpoint();
        std::size_t selected=0;
        for (auto& entry:checkpoint.nodes) {
            entry.node=scene.node(entry.id);
            if (selected==changed.size() || changed[selected].id!=entry.id) continue;
            const auto& projection=changed[selected++];
            const auto& value=*projection.property.value_readonly();
            // Only a real property fork creates new publication cells. Scalar
            // staging must keep existing held references and true bank aliases.
            entry.node.matrix_cache=value.node.matrix_cache;
            entry.node.ordinary_cache=value.node.ordinary_cache;
            entry.node.ordinary_mask_transition=value.node.ordinary_mask_transition;
            entry.node.intermediate_allocation=projection.allocation;
        }
        auto edit=scene.stage_preserved_edit(scene.children(scene_root),checkpoint.nodes,checkpoint.next_sequence);
        if (!scene.commit_edit(std::move(edit)))
            throw std::logic_error("ordinary Scene publication-cell candidate became stale");
    }
    static void retain_property_binding(std::vector<LayerPropertyView>& retired,const ActualLayerBinding& bank) {
        const auto current = bank.current(), next = bank.next_readonly();
        if (current.valid()) retired.push_back(current);
        if (next.valid() && !current.same_owner(next)) retired.push_back(next);
    }
    void prune_ordinary_property_bindings(OrdinaryPropertyBindings& bindings,
            const Scene& current,const Scene& next,std::vector<LayerPropertyView>& retired) {
        for (auto it=bindings.begin();it!=bindings.end();) {
            const auto id=it->first;
            if (!current.contains(id) && !next.contains(id)
                && (!homing_glyph || !homing_glyph->scene.contains(id))) {
                retain_property_binding(retired,it->second);
                if(it->second.has_actual_owner()) {
                    const auto remove=it++;actual_layer_retirements.remove(bindings,remove->first);
                } else it=bindings.erase(it);
            } else ++it;
        }
    }
    OrdinaryPropertyPublication prepare_ordinary_property_publication(
            std::vector<LayerPropertyWrite> writes,std::vector<LayerPropertyView> retired = {},
            std::unique_ptr<ActualDomainEdit> domain={}) {
        if(domain) domain->merge(writes);
        constexpr std::size_t maximum_retired = 4 * LayerPropertyOwners::maximum_owners;
        if (retired_layer_property_edits.size() >= 4096
            || retired_layer_property_views.size() > maximum_retired
            || retired.size() > maximum_retired-retired_layer_property_views.size())
            throw std::length_error("ordinary property retirement exceeds its serial execution bound");
        // All retirement allocations precede G/U/Scene's nonallocating commit.
        if (!writes.empty()) retired_layer_property_edits.reserve(retired_layer_property_edits.size()+1);
        retired_layer_property_views.reserve(retired_layer_property_views.size()+retired.size());
        OrdinaryPropertyPublication result;
        if (!writes.empty()) result.edit.emplace(layer_property_owners->prepare(std::move(writes)));
        result.retired=std::move(retired);
        result.domain=std::move(domain);
        if(result.domain) result.domain->prepare(result.edit ? &*result.edit : nullptr);
        return result;
    }
    void precheck_ordinary_property_publication(const OrdinaryPropertyPublication& value) const {
        if(value.domain) value.domain->precheck();
        if (value.edit && !layer_property_owners->can_commit(*value.edit))
            throw std::logic_error("ordinary property publication became stale or exceeded the shared holder peak");
    }
    void commit_ordinary_property_publication(OrdinaryPropertyPublication&& value) noexcept {
        if (value.edit) {
            if (!layer_property_owners->commit(std::move(*value.edit))) std::terminate();
            retired_layer_property_edits.push_back(std::move(*value.edit));
        }
        if(value.domain) value.domain->commit();
        for (auto& owner:value.retired) retired_layer_property_views.push_back(std::move(owner));
    }
    void retire_ordinary_property_publications() noexcept {
        // Root calls this at the existing post-SlotExecution retirement point.
        const bool previous=editing_layer_state; editing_layer_state=true;
        retired_frame_event_edits.clear();
        retired_hide_drag_latches.clear();
        retired_animation_edits.clear();
        retired_layer_property_edits.clear(); retired_layer_property_views.clear();
        retire_actual_publications();
        editing_layer_state=previous;
    }
    LayerTimeline layer_timeline;
    struct LayerTweenRecovery {
        LayerTweenContinuation token;
        std::shared_ptr<const ScriptTag> action;
        bool attempted = false;
    };
    std::vector<LayerTweenRecovery> layer_tween_continuations;
    bool draining_layer_continuations = false;
    AnimeCommands anime;
    using AnimeImages = std::map<SceneNodeId, std::map<std::uint32_t, SurfaceCache::Image>>;
    AnimeImages anime_images;
    struct AnimationPhasePublication {
        std::shared_ptr<LayerAnimationState> owner;
        LayerAnimationEdit edit;
    };
    using AnimationPhaseBatch = std::vector<AnimationPhasePublication>;
    struct AnimationAppendAdmission {
        SceneNodeId target;
        OrdinaryEventQualificationKey stage;
        std::uint64_t animation_revision;
    };
    std::optional<AnimationAppendAdmission> animation_append_admission;
    mutable std::vector<LayerAnimationEdit> retired_animation_edits;

    bool has_bound_animation(SceneNodeId id) const {
        const auto bound=layer_property_banks.find(id);
        if (bound==layer_property_banks.end()) return false;
        for (const auto& view : {bound->second.current(),bound->second.next_readonly()})
            if (view.valid() && view.animation_state()) return true;
        return false;
    }
    bool has_bound_animations() const {
        for (const auto& bound : layer_property_banks)
            if (has_bound_animation(bound.first)) return true;
        return false;
    }
    std::shared_ptr<LayerAnimationState> selected_animation_state(SceneNodeId id,bool next) const {
        // Read the same live bank authority as held property getters. Missing,
        // retired and failed-fork selections are not repaired by this phase.
        auto owner=ordinary_property_view(id,next).animation_state();
        if (!owner) throw std::logic_error("selected property has no actual Animation subtype");
        return owner;
    }
    void append_animation_phase(AnimationPhaseBatch& staged,const Scene& scene,
            const LayerInteractionStates& states,bool next,
            std::uint32_t common_now,LayerAnimationPhase phase) const {
        for (const auto& binding : layer_property_banks) {
            const auto id=binding.first;
            if (!scene.contains(id)) continue;
            const auto property=ordinary_property_view(id,next);
            const auto owner=property.animation_state();
            if (!owner) continue;
            if (phase!=LayerAnimationPhase::update_query
                && !layer_call_alpha(scene,states,id,phase==LayerAnimationPhase::display)) continue;
            if (std::any_of(staged.begin(),staged.end(),[&](const auto& item){return item.owner==owner;})) continue;
            if (phase==LayerAnimationPhase::update_query && (owner->read()->dirty&4U)) continue;
            if (staged.size()>=AnimeLimits{}.max_animations)
                throw std::length_error("selected Animation phase exceeds the project owner limit");
            staged.push_back({owner,owner->prepare_phase(common_now,phase)});
            if (staged.capacity()>AnimeLimits{}.max_animations)
                throw std::length_error("Animation phase actual capacity exceeded its owner limit");
        }
    }
    void check_animation_metadata_budget(const AnimationPhaseBatch& staged) const {
        const auto wrappers=retired_animation_edits.capacity()*sizeof(LayerAnimationEdit)
            +staged.capacity()*sizeof(AnimationPhasePublication);
        constexpr auto maximum=LayerPropertyOwnerLimits{}.max_metadata_bytes;
        if (wrappers>maximum || !layer_property_owners->metadata_within_budget(maximum-wrappers))
            throw std::length_error("Animation candidate exceeds shared property/event metadata peak");
    }
    void prepare_animation_retirement(const AnimationPhaseBatch& staged) const {
        constexpr std::size_t maximum_retired=4096;
        if (retired_animation_edits.size()>maximum_retired
            || staged.size()>maximum_retired-retired_animation_edits.size())
            throw std::length_error("Animation retirement exceeds its serial execution bound");
        retired_animation_edits.reserve(retired_animation_edits.size()+staged.size());
        if (retired_animation_edits.capacity()>maximum_retired)
            throw std::length_error("Animation retirement capacity exceeds its serial execution bound");
        check_animation_metadata_budget(staged);
    }
    void precheck_animation_publication(const AnimationPhaseBatch& staged) const {
        for (const auto& value : staged)
            if (!value.owner->can_commit(value.edit))
                throw std::logic_error("Animation phase publication became stale");
        check_animation_metadata_budget(staged);
    }
    void commit_animation_publication(AnimationPhaseBatch&& staged) const noexcept {
        // Reserve, all revision checks and joint peak checks happen before any
        // publication. No callable target copy or frame Clone occurs here.
        for (auto& value : staged) {
            if (!value.owner->commit(std::move(value.edit))) std::terminate();
            retired_animation_edits.push_back(std::move(value.edit));
        }
    }
    void append_animation_attachments(SceneAttachments& attachments,const Scene& scene,
            bool next,const AnimationPhaseBatch* staged=nullptr) const {
        for (const auto& binding : layer_property_banks) {
            const auto id=binding.first;
            if (!scene.contains(id)) continue;
            const auto property=ordinary_property_view(id,next);
            const auto owner=property.animation_state();
            if (!owner || !native_layer_visible(id,&scene)) continue;
            auto selected=owner->read();
            if (staged) for (const auto& value : *staged)
                if (value.owner==owner) { selected=value.edit.candidate();break; }
            if (!selected) throw std::logic_error("Animation phase has no selected value");
            // This projection enters Scene's normal incoming context. It does
            // not flatten a frame early or synthesize a GetCache/GetSurface.
            attachments[id].push_back(layer_animation_frame_attachment(*selected,layer_scene_policy,false));
        }
    }
    std::uint32_t query_animation_update(SceneNodeId id,bool next,std::uint32_t common_now) const {
        auto owner=selected_animation_state(id,next);
        if (owner->read()->dirty&4U) return owner->read()->dirty;
        AnimationPhaseBatch staged;
        staged.push_back({owner,owner->prepare_phase(common_now,LayerAnimationPhase::update_query)});
        // Native GetUpdate is a timing/table consumer, not a draw/provider/cache
        // consumer. In particular, do not render or load the candidate frame.
        prepare_animation_retirement(staged);
        precheck_animation_publication(staged);
        commit_animation_publication(std::move(staged));
        return owner->read()->dirty;
    }

    std::uint32_t query_animation_descendants(const Scene& scene, bool next,
            std::uint32_t common_now) const {
        // A one-phase hierarchy query is ordered and stops at the first update.
        // Node IDs are creation identities, not membership order. Retain the
        // selected Scene's actual sibling order and visit each child before its
        // descendants; querying never forks, samples sources or unions banks.
        auto roots = scene.children();
        std::vector<SceneNodeId> pending(roots.rbegin(), roots.rend());
        while (!pending.empty()) {
            const auto id = pending.back(); pending.pop_back();
            const auto binding = layer_property_banks.find(id);
            if (binding != layer_property_banks.end()) {
                const auto selected = ordinary_property_view(id, next);
                if (selected.animation_state() && query_animation_update(id, next, common_now)) return 1;
            }
            const auto children = scene.children(id);
            pending.insert(pending.end(), children.rbegin(), children.rend());
        }
        return 0;
    }

    mutable std::vector<LayerPropertyView> displayed_animation_properties;
    std::vector<LayerPropertyView> stage_displayed_animation_properties(
            const AnimationPhaseBatch& staged) const {
        auto held=displayed_animation_properties;
        for (const auto& value : staged) {
            if (std::any_of(held.begin(),held.end(),[&](const auto& view){return view.animation_state()==value.owner;})) continue;
            LayerPropertyView selected;
            for (const auto& binding : layer_property_banks) {
                for (const auto& view : {binding.second.current(),binding.second.next_readonly()})
                    if (view.valid() && view.animation_state()==value.owner) { selected=view;break; }
                if (selected.valid()) break;
            }
            if (!selected.valid()) throw std::logic_error("displayed Animation has no actual selected property lease");
            constexpr std::size_t maximum=2*AnimeLimits{}.max_animations;
            if (held.size()>=maximum) throw std::length_error("Animation used-update owner capacity exceeded");
            held.push_back(std::move(selected));
            if (held.capacity()>maximum) throw std::length_error("Animation used-update capacity exceeded");
        }
        const auto metadata=layer_property_owners->stats().total_metadata_bytes;
        const auto wrappers=(held.capacity()+displayed_animation_properties.capacity())*sizeof(LayerPropertyView);
        if (metadata>LayerPropertyOwnerLimits{}.max_metadata_bytes
            || wrappers>LayerPropertyOwnerLimits{}.max_metadata_bytes-metadata)
            throw std::length_error("Animation used-update leases exceed the shared metadata peak");
        return held;
    }
    void retire_animation_consumed_updates() {
        if (displayed_animation_properties.empty()) return;
        AnimationPhaseBatch retirement;
        for (const auto& view : displayed_animation_properties) {
            const auto owner=view.animation_state();
            if (!owner) throw std::logic_error("Animation used-update lease lost its actual subtype");
            retirement.push_back({owner,owner->prepare_consumed(4U)});
        }
        prepare_animation_retirement(retirement);
        constexpr std::size_t maximum_retired=4*LayerPropertyOwners::maximum_owners;
        if (retired_layer_property_views.size()>maximum_retired
            || displayed_animation_properties.size()>maximum_retired-retired_layer_property_views.size())
            throw std::length_error("Animation property retirement exceeded the serial bound");
        retired_layer_property_views.reserve(retired_layer_property_views.size()+displayed_animation_properties.size());
        precheck_animation_publication(retirement);
        // Native Stage retires accumulated used bits AFTER root Execute. A
        // new dirty4 raised by that Execute may therefore be retired here too.
        commit_animation_publication(std::move(retirement));
        for (auto& view : displayed_animation_properties)
            retired_layer_property_views.push_back(std::move(view));
        displayed_animation_properties.clear();
    }

    static Point bound_animation_key0_dimensions(const LayerAnimationValue& value) {
        const auto zero=value.frames.find(0);
        if (zero==value.frames.end() || !zero->second || !zero->second->owner)
            throw std::logic_error("Animation dimensions require the actual retained key-zero frame");
        const auto bounds=zero->second->owner->property(false).snapshot().node.logical_bounds();
        return {bounds.width,bounds.height};
    }
    void append_animation_attachments_from_bindings(SceneAttachments& attachments,const Scene& scene,
            const OrdinaryPropertyBindings& bindings,bool next,const AnimationPhaseBatch* staged) const {
        for (const auto& binding : bindings) {
            const auto id=binding.first;
            if (!scene.contains(id)) continue;
            const auto property=next && buffered_layers() ? binding.second.next_readonly() : binding.second.current();
            if (!property.valid() || !layer_property_owners->owns(property))
                throw std::logic_error("Animation candidate has a missing or foreign selected property");
            const auto animation=property.animation_state();
            if (!animation || !native_layer_visible(id,&scene)) continue;
            auto selection=animation->read();
            if (staged) for (const auto& value : *staged)
                if (value.owner==animation) { selection=value.edit.candidate();break; }
            attachments[id].push_back(layer_animation_frame_attachment(*selection,layer_scene_policy,false));
        }
    }
    std::set<SceneNodeId> layer_tween_targets;
    // A captured setter names an actual wrapper, not an installed placement.
    // Weak leases preserve native last-owner retirement; a true Clone may keep
    // the original Group alive through its real property backlink.
    struct LayerTweenOwnerLease {
        std::weak_ptr<LayerOwnedChild> owner;
        bool current_only=false;
        LayerTweenOwnerLease(const std::shared_ptr<LayerOwnedChild>& value,bool only=false):owner(value),current_only(only){}
        auto lock() const {return owner.lock();}
        bool expired() const noexcept {return owner.expired();}
    };
    using LayerTweenOwners = std::map<SceneNodeId,LayerTweenOwnerLease>;
    LayerTweenOwners layer_tween_owners;
    struct LayerTweenSequence {
        std::vector<LayerTweenChild> children;
        LayerTweenOwners owners;
    };
    std::optional<LayerTweenSequence> layer_tween_sequence;
    LayerTimeline scene_transition_timeline{{1, 1}};
    enum class SceneTransitionAdvance { clock, decide };
    struct SceneTransition {
        std::shared_ptr<const RgbaImage> snapshot;
        DrawList captured_frame;
        std::optional<RuleTransitionDraw> rule;
        unsigned width = 0, height = 0;
        float alpha = 0;
        bool input = true;
        bool next_properties_changed = false;
    };
    struct BowsLoadRollback;
    std::shared_ptr<BowsLoadRollback> bows_transition_rollback;
    void accept_bows_transition();
    bool rollback_bows_transition() noexcept;
    bool bows_failure_restored = false;
    bool bows_transition_completed = false;
    const int* bows_held_lua_filters = nullptr;
    std::optional<SceneTransition> scene_transition;
    enum class SceneTransitionType { immediate, crossfade, rule };
    struct SceneTransitionRequest {
        unsigned width, height;
        std::uint32_t duration;
    };
    struct GlyphConfiguration {
        bool enabled = false, rp_enabled = false, homing = false;
        std::string layer, rp_layer;
        std::int32_t left = 0, top = 0, rp_left = 0, rp_top = 0;
    };
    std::map<std::string, GlyphConfiguration, std::less<>> glyph_configurations;
    std::string active_glyph;
    bool active_glyph_homing = false;
    struct GlyphHomingState {
        TextWaitIconHolder identity;
        TextOwnerId destination = 0;
        RetainedLayerSubtree tree;
        Scene scene;
        LayerEventRegistry events;
        LayerInteractionStates states;
        std::set<SceneNodeId> unforked;
        explicit GlyphHomingState(SceneLimits limits, std::size_t retained_nodes)
            : scene(limits), events({retained_nodes, LayerEventRegistry::maximum_payload_bytes}) {}
    };
    std::shared_ptr<GlyphHomingState> homing_glyph;
    bool layer_publication_pending = false, editing_layer_state = false;
    bool restoring_bows_transaction = false;
    struct TemporaryDragBinding {
        SceneNodeId node = scene_root; // Capture locator only, never restore authority.
        bool next = false;
        LayerPropertyView property; // Strong actual property lease when present.
    };
    struct TemporaryDragLatch {
        std::shared_ptr<LayerEventHolder> holder;
        bool original_draggable = false;
        std::vector<TemporaryDragBinding> bindings;
    };
    struct TemporaryDragWrite {
        std::shared_ptr<LayerEventHolder> holder;
        LayerEventEdit edit;
    };
    struct TemporaryDragBatch {
        std::vector<TemporaryDragWrite> writes;
        std::vector<TemporaryDragLatch> latches;
    };
    std::vector<TemporaryDragLatch> hide_drag_latches;
    std::vector<TemporaryDragLatch> retired_hide_drag_latches;
    DeferredLayerEvents deferred_layer_events;
    std::array<bool, 2> layer_once{};
    bool layer_events_suppressed = false;
    bool project_message_hide = false, project_message_hidden = false;
    bool hide_uses_alpha = false;
    bool hide_touch_hold = false;
    std::optional<std::int32_t> hide_previous_status;
    struct HideTextActivity {
        std::shared_ptr<TextLayers> receiver;
        TextOwnerId message = 0;
        std::uint64_t page_generation = 0;
        std::optional<SceneNodeId> root;
        std::shared_ptr<const ScriptResidentActivity> resident;
    };
    std::shared_ptr<HideTextActivity> hide_text_activity;
    AvoidConfiguration avoid;
    SurfaceCache::Image avoid_overlay;
    bool avoid_active = false, script_frame_avoided = false;
    LayerTree layers;
    LayerTree current_layers;
    ImageLoadLimits layer_image_limits;
    const bool layer_shader_compiler_available;
    LayerShaderRegistry layer_shaders;
    BacklogStore backlog;
    std::shared_ptr<BacklogView> backlog_view;
    std::map<SceneNodeId,std::shared_ptr<BacklogView>> backlog_roots;
    std::string backlog_message_layer, backlog_layer_name;
    bool backlog_message_layer_configured = false;
    BowBacklogIcons backlog_icons;
    std::vector<std::string> backlog_hide_layers;
    BacklogViewOptions backlog_scroll_options;
    std::optional<SceneNodeId> backlog_bound_root;
    std::optional<std::int32_t> backlog_previous_status;
    TextOwnerId backlog_menu_owner=0;
    bool backlog_requested=false, backlog_restoring=false;
    BacklogTweenBanks backlog_directional; // Independent owning host configuration, never Text show/hide.
    std::vector<std::weak_ptr<TextLayers>> text_manager_owners;
    struct BacklogTextActivity {
        std::shared_ptr<BacklogActualTextTemplate> text_template;
        std::shared_ptr<TextLayers> source, receiver;
        TextOwnerId source_message = 0, message = 0;
        std::string source_name;
        bool source_layered = false, source_preparing = true;
        std::optional<SceneNodeId> source_root, root;
        std::weak_ptr<BacklogView> view;
        std::shared_ptr<const ScriptResidentActivity> resident;
    };
    std::shared_ptr<BacklogTextActivity> backlog_text_activity;
    // Every installed view keeps its actual row/source activity. A later bind
    // changes the selected view without discarding earlier attached owners.
    std::map<SceneNodeId,std::shared_ptr<BacklogTextActivity>> backlog_root_activities;
    // A failed real Enter may retain a completed View/Text prefix without a
    // resident Script frame. It is a distinct non-archiveable preparation phase.
    std::shared_ptr<BacklogTextActivity> backlog_preparing_activity;
    std::shared_ptr<BacklogView> backlog_preparing_view;
    struct BacklogOutgoingText {
        std::shared_ptr<TextLayers> owner;
        TextOwnerId message = 0;
        std::optional<SceneNodeId> root;
        LayerPropertyView property;
    };
    std::vector<BacklogOutgoingText> backlog_outgoing_text;
    std::optional<ExecMenuTransition> exec_menu_transition;
    std::optional<std::uint32_t> exec_menu_requested_at;
    struct PendingHistoryPage {
        std::list<ScriptTag> tags;
        std::size_t bytes = 0;

        CapturedHistory capture() const { return {tags.begin(), tags.end()}; }
    };
    using PendingHistory = std::map<std::string, PendingHistoryPage, std::less<>>;
    PendingHistory pending_history;
    std::size_t pending_history_bytes = 0;
    std::map<std::string, ScriptTag> bows_page_prohibit, bows_current_prohibit;
    std::map<std::string, ScriptTag> bows_page_indent, bows_current_indent;
    std::map<TextOwnerId, std::uint64_t> history_font_origin_epochs;
    SaveIntentCallback story_save;
    std::function<std::vector<TextAlphaTween>(bool)> text_tweens;
    DialogNotificationProvider dialog_notification;
    DialogModalProvider dialog_modal;
    DialogModalService modal_dialog;
    std::unique_ptr<VideoService> video;
    ResourceStreamLimits video_stream_limits;
    VideoDecodeLimits video_decode_limits;
    VideoServiceLimits video_service_limits;
    std::map<SceneNodeId, VideoHandle> video_layers;
    std::vector<VideoCompletion> video_completions;
    std::size_t video_completion_index = 0;
    bool consuming_video_completions = false;
    std::optional<VideoHandle> fullscreen_video;
    OpenPlatformFullscreenVideo open_platform_movie;
    std::unique_ptr<PlatformFullscreenVideo> platform_movie;
    std::shared_ptr<const ResourceStream> platform_movie_source;
    std::int32_t platform_movie_gain = 0;
    std::uint64_t resumed_movie_offset = 0;
    bool has_fullscreen_video() const noexcept { return fullscreen_video.has_value() || bool(platform_movie); }
    std::optional<FullscreenVideoPresentation> fullscreen_video_presentation;
    VideoBackendMode fullscreen_video_backend = VideoBackendMode::vmr7;
    VideoAspectPolicy fullscreen_video_aspect = VideoAspectPolicy::preserve_picture;
    VideoSkipPolicy fullscreen_video_skip = VideoSkipPolicy::advance_or_active_skip;
    FontCache font_cache;
    AudioLimits audio_limits;
    AudioService audio;
    struct SoundFinishEntry { ScriptTag block; std::size_t bytes; };
    std::map<AudioHandle, SoundFinishEntry> sound_finish_events;
    std::size_t sound_finish_bytes = 0;
    SavedSeCommands saved_seplay;
    std::optional<ScriptTag> saved_default_sound;
    std::vector<AudioHandle> sound_completions;
    std::size_t sound_completion_index = 0;
    bool sound_completions_reported = false;
    bool consuming_sound_completions = false;
    HttpResponseService http;
    bool audio_loading = false;
    std::array<std::uint64_t, 320> key_overrides{};
    RandomGenerator random_generator;
    LogOptions log_options;
    DebugCommandState debug_command;
    std::function<void(const LogEntry&)> log_sink;
    LogBuffer log_buffer;
    std::deque<LogEntry> log_frames;
    int log_filter = LUA_NOREF;
    int host_log_trampoline = LUA_NOREF, log_filter_trampoline = LUA_NOREF;
    int tag_filter_trampoline = LUA_NOREF, dispatch_trampoline = LUA_NOREF, pump_trampoline = LUA_NOREF;
    EventQueue events;
    std::deque<EventRecord> event_frames;
    std::function<void(const EventRecord&)> event_sink;
    PlatformStringQuery platform_string;
    std::optional<ScreenDimensions> screen_dimensions;
    FullscreenQuery fullscreen;
    UnixTimeQuery unix_time;
    ExecutableParametersQuery executable_parameters;
#if SELENIS_HAS_SERICA
    PsbEmoteBackend psb_emote;
#endif
    bool serica_present = false;
    bool* bows_serica_create_requested = nullptr;
    KeyConfiguration key_configuration;
    ReferenceCommandStats reference_commands;
    MouseCommandState mouse_command{0}; // Explicit project initial value.
    bool hide_allowed = false, rclick_allowed = false;
    int event_filter = LUA_NOREF, event_filter_trampoline = LUA_NOREF;
    int event_dispatch_trampoline = LUA_NOREF, event_pump_trampoline = LUA_NOREF;
    int frame_trampoline = LUA_NOREF, wait_trampoline = LUA_NOREF, skip_trampoline = LUA_NOREF;
    int deferred_replay_trampoline = LUA_NOREF;
    std::array<int, 3> notification_trampolines{};
    std::array<std::string, 7> event_handlers, staged_event_handlers;
    struct CallbackFrame { int slot; std::string path; std::map<std::string, std::string> parameters; };
    std::deque<CallbackFrame> callback_frames;
    int handler_trampoline = LUA_NOREF;
    std::deque<ScriptTag> lua_call_frames;
    int lua_call_trampoline = LUA_NOREF;
    std::size_t lua_call_count = 0, lua_call_failures = 0;
    bool click_waiting = false, pumping_events = false, event_result = false;
    bool pending_wait = false;
    std::size_t event_budget = 256, events_processed = 0;
    lua_State* lua = nullptr;
    std::unique_ptr<LuaResourceIo> resource_io;
    std::shared_ptr<IsolatedFileStore> lua_io_store;
    ResourceExists save_resource_exists;
    std::unique_ptr<LuaSystemServices> system_services;
    std::unique_ptr<LuaPluto> pluto;
    std::string scratch;
    std::optional<std::string> resource_bytes;
    struct PngCommentFrame { PngComments comments; std::size_t bytes = 0; };
    std::deque<PngCommentFrame> png_comment_frames;
    std::size_t png_comment_return_bytes = 0;
    int png_comment_trampoline = LUA_NOREF;
    MagicPaths magic_paths;
    std::string magic_name, magic_target;
    CommandQueue commands;
    VariableStore variables;
    std::optional<ScriptValue> variable_scratch;
    std::deque<std::string> return_frames;
    std::array<int, 5> return_trampolines{};
    std::size_t return_depth = 0;
    std::deque<ScriptTag> command_frames;
    std::map<std::string, Runtime::CommandHandler> native_commands;
    std::map<std::string, int> lua_commands;
    int tag_filter = LUA_NOREF, engine_reference = LUA_NOREF;
    bool pumping = false;
    std::size_t pump_budget = 256, pumped = 0;
    ScriptScheduler script;
    std::shared_ptr<const int> checkpoint_owner = std::make_shared<const int>(0);
    DebugSkipRequest debug_skip_request;
    std::int32_t debug_skip_target = 0;
    SkipCommandState skip;
    AutomodeCommandState automode;
    MacroCommands macros;
    std::uint64_t macro_calls = 0;
    AutosavePolicy autosave;
    std::optional<ScriptTag> script_block;
    ReadTracking read_tracking;
    std::unique_ptr<VariablePersistence> variable_persistence;
    std::optional<BowSaveArchive> loaded_bows_archive;
    std::map<std::string, std::vector<ScriptTag>> bows_stage_layers;
    bool replaying_bows_stage = false;
    void erase_bows_stage_subtree(const std::string& root) {
        // Only keys starting with root can be the exact entry or a descendant.
        // Other shared prefixes (e.g. 1.20 vs 1.2) keep their command records.
        auto it=bows_stage_layers.lower_bound(root);
        while (it!=bows_stage_layers.end() && it->first.compare(0,root.size(),root)==0) {
            if (it->first.size()==root.size() || it->first[root.size()]=='.')
                it=bows_stage_layers.erase(it);
            else
                ++it;
        }
    }
    void ensure_bows_stage_ancestors(std::string_view id) {
        std::size_t pos = 0;
        while ((pos = id.find('.', pos)) != std::string_view::npos) {
            bows_stage_layers.try_emplace(std::string(id.substr(0, pos)));
            ++pos;
        }
    }
    void merge_bows_stage_command(const ScriptTag& block,
                                  std::initializer_list<std::string_view> filter_keys) {
        const auto id = block.parameters.find("id");
        if (id == block.parameters.end() || id->second.empty()) return;
        ensure_bows_stage_ancestors(id->second);
        auto& blocks = bows_stage_layers[id->second];
        for (auto it = blocks.rbegin(); it != blocks.rend(); ++it) {
            if (it->name != block.name) continue;
            bool matches = true;
            for (const auto key : filter_keys) {
                const auto incoming = block.parameters.find(std::string(key));
                const auto existing = it->parameters.find(std::string(key));
                if (incoming == block.parameters.end() || existing == it->parameters.end()
                    || incoming->second != existing->second) {
                    matches = false;
                    break;
                }
            }
            if (!matches) continue;
            for (const auto& [key, value] : block.parameters) it->parameters[key] = value;
            return;
        }
        blocks.push_back(block);
    }
    void purge_bows_stage_command(const std::string& id, std::string_view command,
                                  const std::map<std::string, std::string>& filter) {
        const auto bucket = bows_stage_layers.find(id);
        if (bucket == bows_stage_layers.end()) return;
        auto& blocks = bucket->second;
        blocks.erase(std::remove_if(blocks.begin(), blocks.end(), [&](const ScriptTag& block) {
            if (block.name != command) return false;
            for (const auto& [key, value] : filter) {
                const auto field = block.parameters.find(key);
                if (field == block.parameters.end() || field->second != value) return false;
            }
            return true;
        }), blocks.end());
    }
    void record_bows_stage_command(const ScriptTag& tag) {
        if (replaying_bows_stage) return;
        const auto id_it = tag.parameters.find("id");
        if (id_it == tag.parameters.end() || id_it->second.empty()) return;
        const std::string& id = id_it->second;
        if (builtin_command_route(tag.name) == "lydel") {
            erase_bows_stage_subtree(id);
            return;
        }
        if (tag.name == "lytweendel") {
            purge_bows_stage_command(id, "lytween", {});
            return;
        }
        if (tag.name == "lyc" || tag.name == "video") {
            erase_bows_stage_subtree(id);
            ensure_bows_stage_ancestors(id);
            bows_stage_layers[id].push_back(tag);
            return;
        }
        if (tag.name == "anime") {
            const auto mode_it = tag.parameters.find("mode");
            const std::string_view mode = mode_it != tag.parameters.end() ? std::string_view(mode_it->second) : std::string_view{};
            if (mode == "init") {
                erase_bows_stage_subtree(id);
                ensure_bows_stage_ancestors(id);
                bows_stage_layers[id].push_back(tag);
            } else if (mode == "add" || mode == "end") {
                ensure_bows_stage_ancestors(id);
                bows_stage_layers[id].push_back(tag);
            }
            return;
        }
        if (tag.name == "lyprop") {
            merge_bows_stage_command(tag, {});
            return;
        }
        if (tag.name == "lyevent") {
            const auto target = layers.lookup(id);
            const auto type = tag.parameters.find("type"), mode = tag.parameters.find("mode");
            if (!target || type == tag.parameters.end() || mode == tag.parameters.end()
                || !parse_layer_event_type(type->second) || !parse_layer_event_mode(mode->second)) return;
            const std::map<std::string, std::string> type_filter{{"type", type->second}};
            if (mode->second == "init") {
                purge_bows_stage_command(id, "lyevent", type_filter);
                ensure_bows_stage_ancestors(id);
                bows_stage_layers[id].push_back(tag);
                return;
            }
            if (mode->second == "reset") {
                purge_bows_stage_command(id, "lyevent", type_filter);
                return;
            }
            const std::map<std::string, std::string> disable_filter{
                {"mode", "disable"}, {"type", type->second}};
            const bool enable = mode->second == "enable";
            const auto apply = [&](const std::string& key) {
                if (enable) purge_bows_stage_command(key, "lyevent", disable_filter);
                else {
                    auto block = tag;
                    block.parameters["id"] = key;
                    merge_bows_stage_command(block, {"mode", "type"});
                }
            };
            apply(id);
            auto pending = layers.children(target->id);
            while (!pending.empty()) {
                auto child = std::move(pending.back());
                pending.pop_back();
                apply(id + child.name.substr(target->name.size()));
                if (child.kind == LayerTreeKind::group) {
                    auto descendants = layers.children(child.id);
                    pending.insert(pending.end(), descendants.begin(), descendants.end());
                }
            }
            return;
        }
        if (tag.name == "lytween") {
            ensure_bows_stage_ancestors(id);
            bows_stage_layers[id].push_back(tag);
            return;
        }
    }
    int script_trampoline = LUA_NOREF;
    bool script_stepping = false, script_decision = false;
    bool script_frame = false, script_frame_stopped = false;
    bool exit_requested = false;
    std::size_t script_frame_pcm_frames = 0;
    std::uint32_t script_now = 0;
    bool script_clock_recorded = false;
    std::size_t script_consumed = 0;
    std::string script_query_file;
    struct ScriptQueryFrame { std::string file; std::optional<ScriptTag> block; };
    std::deque<ScriptQueryFrame> script_query_frames;
    int script_query_trampoline = LUA_NOREF;
    struct PendingScriptLoad {
        std::string logical_id, provider_key, chunk_name;
        std::vector<ScriptTag> blocks;
        std::map<std::string, std::size_t> labels;
        std::vector<std::pair<std::size_t, std::string>> bodies;
        std::vector<IetWarning> warnings;
        bool asb = false;
    };
    std::unique_ptr<PendingScriptLoad> pending_script_load;
    std::deque<ScriptStackSnapshot> script_stack_return_frames;
    std::size_t script_stack_return_bytes = 0;
    int script_stack_return_trampoline = LUA_NOREF;
    struct WaitReasonFrame {
        std::optional<std::uint32_t> deadline;
        std::string sound;
        bool text_display = false, text_clear = false;
        std::optional<std::string> video;
    };
    std::deque<WaitReasonFrame> wait_reason_frames;
    int wait_reason_trampoline = LUA_NOREF;
    std::string script_position_file;
    struct IncludeFrame { std::string path, bytes, chunk_name; };
    std::vector<IncludeFrame> frames;
    std::vector<ScriptDiagnostic> diagnostics;
    std::vector<ScriptDiagnostic> command_warnings;
    std::size_t dropped_command_warnings = 0;
    CommandErrorPolicy command_error_policy = CommandErrorPolicy::strict;
    bool observe_commands = false;
    std::uint64_t observed_commands = 0;
    std::optional<CommandObservation> last_command_observation;
    std::string failed_path;
    std::size_t dropped = 0;
    bool running = false, reading_script_resource = false, loading_asb_program = false;
    static constexpr std::size_t maximum_include_depth = 32;
    static constexpr std::size_t maximum_diagnostics = 128;
    struct StagedScriptState {
        VariableStore variables;
        ScriptScheduler script;
        CommandQueue commands;
        AutomodeCommandState automode;
        StagedScriptState(const Impl& current, const RuntimeScriptCheckpoint::Data& incoming)
            : variables(incoming.variables), script(current.script), automode(incoming.automode) {
            script.restore_checkpoint(incoming.script, commands, variables);
        }
    };
    void publish_script_state(StagedScriptState& staged, const RuntimeScriptCheckpoint::Data& incoming) noexcept {
        static_assert(std::is_nothrow_move_assignable_v<VariableStore>);
        static_assert(std::is_nothrow_move_assignable_v<ScriptScheduler>);
        static_assert(std::is_nothrow_move_assignable_v<CommandQueue>);
        static_assert(std::is_nothrow_move_assignable_v<AutomodeCommandState>);
        static_assert(std::is_nothrow_copy_assignable_v<SkipCommandState>);
        static_assert(std::is_nothrow_copy_assignable_v<AutosavePolicy>);
        variables = std::move(staged.variables);
        script = std::move(staged.script);
        commands = std::move(staged.commands);
        click_waiting = incoming.click_waiting;
        debug_skip_target = incoming.debug_skip_target;
        skip = incoming.skip;
        automode = std::move(staged.automode);
        autosave = incoming.autosave;
        backlog.restore_menu_permission(incoming.backlog_menu_allowed);
        mouse_command.autohide = incoming.mouse_autohide;
        hide_allowed = incoming.hide_allowed; rclick_allowed = incoming.rclick_allowed;
    }
    TextFontResolver text_font_resolver(RuntimeOptions& options) {
        if (!options.enable_resource_fonts) return std::move(options.text_font);
        if (options.text_font)
            throw std::invalid_argument("resource fonts cannot replace an explicit layout provider");
        return {};
    }
    std::optional<std::string> read_font_face(std::string_view path) const {
        if (path == platform_default_font_face)
            return rebuild_options.platform_default_font
                ? std::optional<std::string>(*rebuild_options.platform_default_font) : std::nullopt;
        const auto key = magic_paths.resolve(path);
        return key ? resources->read(*key) : std::nullopt;
    }
    std::optional<ImmutableResourceIdentity> font_face_identity(std::string_view path) const {
        if (path == platform_default_font_face) {
            if (!rebuild_options.platform_default_font) return std::nullopt;
            return ImmutableResourceIdentity{rebuild_options.platform_default_font, std::string(path)};
        }
        const auto key = magic_paths.resolve(path);
        return key ? resources->immutable_identity(*key) : std::nullopt;
    }
    static FontStyle fresh_font_style(const RuntimeOptions& options) {
        FontStyle fresh;
        if (options.platform_default_font) fresh.face = fresh.ruby_face = platform_default_font_face;
        return fresh;
    }
    TextFontSelector resource_font_selector(const RuntimeOptions& options) {
        if (!options.enable_resource_fonts) return {};
#ifdef SELENIS_FREETYPE
        return [this, policy = options.resource_missing_glyph_policy, limits = options.resource_font_limits](const FontStyle& style, FontBackendSelection& selection) -> TextFontBlockSelection {
            if (!resource_fonts) resource_fonts = std::make_unique<FreeTypeFont>(
                [this](std::string_view path) { return read_font_face(path); },
                FreeTypeFontOptions{FreeTypeFontProfile::observedCellNoHinting, 0, limits, policy},
                [this](std::string_view path) { return font_face_identity(path); });
            const bool initialized = resource_fonts->begin_block(style, selection);
            return {[this, selection](char32_t code, const FontStyle& request) {
                return resource_fonts->resolve_selected(code, request, selection, &font_cache);
            }, initialized};
        };
#else
        throw std::invalid_argument("this core was built without the optional FreeType backend");
#endif
    }
    explicit Impl(std::shared_ptr<Host> value, std::shared_ptr<const Resources> mounted, RuntimeOptions options,
                  bool reconstructing = false, std::size_t idle_file_bytes = 0)
        : rebuild_options(options), mounted_resources(mounted),
          host(std::move(value)), resources(runtime_resources(std::move(mounted), options.lua_io_store)), surface_limits(options.surface_limits),
          idle_file_pixel_budget(idle_file_bytes),
          asb_identifier_policy(detail::checked_identifier_policy(options.asb_identifier_policy)),
          input_controller(options.input_max_touches, options.input_max_history_points),
          window_notification_profile(options.window_notification_profile),
          history_text_template{std::move(options.text_layout),text_font_resolver(options),
                                resource_font_selector(options),options.text_geometry,{},layer_property_owners,
                                fresh_font_style(options)},
          primary_text_owner(std::make_shared<TextLayers>(history_text_template.layout, TextLayersLimits{},
              history_text_template.font, history_text_template.geometry, history_text_template.select_font,
              layer_property_owners, history_text_template.fresh_font)), text_layers(*primary_text_owner),
          layer_scene(options.layer_scene_limits),
          pending_layer_scene(options.layer_scene_limits), layer_scene_policy(options.layer_scene_limits),
          layer_timeline(options.layer_timeline_limits),
          project_message_hide(options.enable_project_message_hide),
          layers(options.layer_tree_limits), current_layers(options.layer_tree_limits), layer_image_limits(options.layer_image_limits),
          layer_shader_compiler_available(static_cast<bool>(options.layer_shader_compiler)),
          layer_shaders(resources, std::move(options.layer_shader_compiler), [this](std::string_view path) {
              const auto key = magic_paths.resolve(path);
              if (!key) throw std::invalid_argument("layer shader resource alias is not registered");
              return *key;
          }),
          backlog(options.backlog_limits), backlog_directional(std::move(options.backlog_tweens)),
          story_save(std::move(options.story_save)), text_tweens(std::move(options.text_tweens)),
          dialog_notification(std::move(options.dialog_notification)),
          dialog_modal(std::move(options.dialog_modal)),
          font_cache(options.font_cache_limits),
          audio_limits(options.audio_limits), audio(options.audio_limits), http(options.http_response_limits),
          random_generator(options.random_seed),
          log_options(options.logging),
          debug_command{options.logging.enabled ? 1 : 0, options.logging.maximum_level},
          log_sink(std::move(options.log_sink)),
          event_sink(std::move(options.event_sink)), platform_string(std::move(options.platform_string)),
          screen_dimensions(options.screen_dimensions), fullscreen(std::move(options.fullscreen)),
          unix_time(options.lua_system_services.wall_time),
          executable_parameters(std::move(options.executable_parameters)),
          reference_commands{options.reference_command_profile, 0},
          script(asb_identifier_policy), macros(asb_identifier_policy),
          read_tracking({}, asb_identifier_policy) {
        if (options.defer_serica_provider && !options.enable_psb_emote) {
            serica_present = serica_compiled && options.allow_serica_provider;
        } else {
            serica_present = options.allow_serica_provider && serica_available();
        }
        if (!serica_present) {
            rebuild_options.enable_psb_emote = false;
            rebuild_options.psb_frame_renderer.reset();
        }
        observe_commands = options.observe_commands;
        script_charset = engine_charset(static_cast<std::int32_t>(options.script_charset));
        if (!options.enable_native_iet_frontend
            && (script_charset != EngineCharset::utf8 || options.iet_tag_configuration))
            throw std::invalid_argument("script charset/tag.ini selection requires native-profile IET");
        if (options.enable_native_iet_frontend) {
            IetParserOptions parser;
            parser.charset = script_charset;
            parser.tag_configuration = options.iet_tag_configuration ? &*options.iet_tag_configuration : nullptr;
            native_iet_parser.emplace(parser); // Constructor takes an owning document copy.
        }
        if (options.host_save_path) magic_paths.set_save_data_path(*options.host_save_path);
        if (options.story_slots) initialize_slots(*options.story_slots);
        if (options.screenshot_output) {
            if (!options.screenshot_output->store || (options.screenshot_output->name_space.empty()
                && !(options.host_save_path && options.host_save_path->directory().empty())))
                throw std::invalid_argument("screenshot output requires a store and namespace");
            if (!options.screenshot_output->name_space.empty())
                options.screenshot_output->name_space = IsolatedFileStore::key(options.screenshot_output->name_space);
            screenshot_output = std::move(options.screenshot_output);
        } else if (options.story_slots && options.story_slots->store) {
            screenshot_output = ScreenshotOutput{options.story_slots->store,
                options.story_slots->slot_namespace.empty() ? "screenshots" :
                    IsolatedFileStore::key(options.story_slots->slot_namespace + "/screenshots")};
        }
        input_controller.bind_key_queue(key_input);
        save_resource_exists = std::move(options.save_resource_exists);
        video_stream_limits = options.video_stream_limits;
        video_decode_limits = options.video_decode_limits;
        open_platform_movie = std::move(options.open_platform_fullscreen_video);
        video_service_limits = options.video_service_limits;
        if (options.enable_scene_raster_cache) {
            current_raster_cache = std::make_unique<SceneRasterCache>(options.scene_raster_cache_limits);
            next_raster_cache = std::make_unique<SceneRasterCache>(options.scene_raster_cache_limits);
        }
        if (options.enable_resource_video) {
            if (!video_ffmpeg_available())
                throw std::invalid_argument("this core was built without the optional FFmpeg video backend");
            if (audio_limits.output_sample_rate != VideoAudioBlock::sample_rate)
                throw std::invalid_argument("resource video requires the 48 kHz project audio mixer");
            video = std::make_unique<VideoService>(video_service_limits);
        }
        if (!host) throw std::invalid_argument("a host is required");
        if (options.platform_default_font) {
            if (!options.enable_resource_fonts)
                throw std::invalid_argument("platform default font requires resource fonts");
            if (options.platform_default_font->empty()
                || options.platform_default_font->size() > options.resource_font_limits.max_font_bytes)
                throw std::invalid_argument("platform default font bytes exceed their limits or are empty");
        }
        if (options.resource_missing_glyph_policy != FreeTypeMissingGlyphPolicy::Reject
            && options.resource_missing_glyph_policy != FreeTypeMissingGlyphPolicy::FaceNotdef)
            throw std::invalid_argument("unsupported resource missing-glyph policy");
        if (!options.enable_resource_fonts && options.resource_missing_glyph_policy != FreeTypeMissingGlyphPolicy::Reject)
            throw std::invalid_argument("missing-glyph policy requires resource fonts");
        if (options.initialize_lua_platform_variables && !options.enable_lua_system_services)
            throw std::invalid_argument("platform variables require explicit Lua system services");
        if (!options.enable_lua_pluto
            && options.lua_pluto_write_format != LuaPlutoWriteFormat::native_data_le64)
            throw std::invalid_argument("Pluto write format requires the explicit Lua Pluto service");
        if (screen_dimensions && (screen_dimensions->width <= 0 || screen_dimensions->height <= 0))
            throw std::invalid_argument("logical screen dimensions must both be positive int32 values");
        if (reference_commands.profile != ReferenceCommandProfile::none
            && reference_commands.profile != ReferenceCommandProfile::android_arm64_rev3294)
            throw std::invalid_argument("unsupported reference command profile");
        if (window_notification_profile != WindowNotificationProfile::none
            && window_notification_profile != WindowNotificationProfile::windows_x64_rev3139)
            throw std::invalid_argument("unsupported window notification profile");
        if (!platform_string) platform_string = []() -> std::string {
#if defined(__ANDROID__)
            return "android";
#elif defined(_WIN32)
            return "windows";
#elif defined(__APPLE__)
            return "darwin";
#elif defined(__linux__)
            return "linux";
#else
            throw std::logic_error("var os requires explicit metadata for this build platform");
#endif
        };
        if (log_options.maximum_level < 0 || log_options.maximum_level > 3)
            throw std::invalid_argument("maximum log level must be from 0 to 3");
        const bool fresh_startup = !reconstructing && (options.startup_metadata || options.system_configuration);
        if (fresh_startup) initialize_startup_defaults(variables);
        if (options.variable_persistence) {
            variable_persistence = std::make_unique<VariablePersistence>(std::move(*options.variable_persistence));
            variable_persistence->load(variables, read_tracking);
        }
        if (fresh_startup) {
            const StartupMetadata metadata = options.startup_metadata.value_or(StartupMetadata{});
            set_fixed_system_variables(variables, metadata);
        } else if (!reconstructing && options.host_save_path) {
            variables.set("s.savepath", ScriptValue(options.host_save_path->script_path()));
        }
        command_error_policy = options.command_error_policy;
        lua = luaL_newstate();
        if (!lua) throw std::bad_alloc();
        // Open only supported libraries; clearing globals after openlibs leaves
        // private loaded-library entries and their OS functions reachable.
        for (const lua_CFunction library : {luaopen_base, luaopen_table, luaopen_string, luaopen_math, selenis_open_traceback}) {
            lua_pushcfunction(lua, library);
            lua_pushliteral(lua, "");
            lua_call(lua, 1, 0);
        }
        for (const char* name : {"loadfile", "dofile"}) {
            lua_pushnil(lua);
            lua_setglobal(lua, name);
        }
        try {
            register_api();
            lua_io_store = std::move(options.lua_io_store);
            if (options.enable_readonly_lua_io || lua_io_store) {
                resource_io = std::make_unique<LuaResourceIo>([binding=lua_context.get()](std::string_view path) {
                    const auto key = binding->target->magic_paths.resolve(path);
                    return key ? binding->target->resources->read(*key) : std::nullopt;
                }, options.lua_io_limits, lua_io_store, options.host_save_path);
                resource_io->install(lua);
            }
            if (options.enable_lua_system_services) {
                system_services = std::make_unique<LuaSystemServices>(std::move(options.lua_system_services));
                system_services->install(lua);
                if (options.initialize_lua_platform_variables) {
                    const auto platform = system_services->query_platform();
                    if (platform.windows_version) variables.set("s.windowsversion", *platform.windows_version);
                }
            }
            if (options.enable_lua_pluto) {
                pluto = std::make_unique<LuaPluto>(options.lua_pluto_limits, options.lua_pluto_write_format);
                pluto->install(lua);
            }
        } catch (...) {
            lua_close(lua); lua = nullptr; throw;
        }
    }
    void close_owned_lua() {
        if (!lua || !owns_lua) return;
        bows_transition_rollback.reset();
        // A finalizer cannot replace the owner of the VM being closed.
        slot_busy = true;
        // Official CLua retires its three filters before normal VM finalizers.
        // Keep the engine/command owners alive while those finalizers execute.
        luaL_unref(lua, LUA_REGISTRYINDEX, std::exchange(tag_filter, LUA_NOREF));
        luaL_unref(lua, LUA_REGISTRYINDEX, std::exchange(event_filter, LUA_NOREF));
        luaL_unref(lua, LUA_REGISTRYINDEX, std::exchange(log_filter, LUA_NOREF));
        for (const auto& callback : slider_callbacks)
            luaL_unref(lua, LUA_REGISTRYINDEX, callback.second);
        slider_callbacks.clear();
        lua_close(lua); lua = nullptr;
    }
    ~Impl() { retire_actual_renderer_generation();stop_retired_surface_workers();close_owned_lua(); }
    void require_surface_owner() const {
        if (surface_owner != std::this_thread::get_id())
            throw std::logic_error("Runtime Surface operations require the construction thread");
    }
    SurfaceCache& surface_cache() const {
        require_surface_owner();
        if (!surfaces) surfaces = std::make_shared<SurfaceCache>(resources, surface_limits,
            SurfaceCache::Decoder{}, SurfaceSourceMode::image_candidates, idle_file_pixel_budget);
        return *surfaces;
    }
    void require_input_owner() const {
        if (surface_owner != std::this_thread::get_id())
            throw std::logic_error("Runtime input operations require the construction thread");
    }
    void require_font_owner() const {
        if (surface_owner != std::this_thread::get_id())
            throw std::logic_error("Runtime font operations require the construction thread");
    }
    void require_audio_owner() const {
        if (surface_owner != std::this_thread::get_id())
            throw std::logic_error("Runtime audio operations require the construction thread");
    }
    void require_audio_mutation() const {
        require_audio_owner();
        if (running || loading_asb_program || reading_script_resource || audio_loading || consuming_sound_completions)
            throw std::logic_error("external audio mutation during execution/loading is unsupported");
    }
    static bool sound_finish_command(std::string_view name) noexcept {
        return name == "setonsoundfinish" || name == "delonsoundfinish";
    }
    void cancel_sound_finish(AudioHandle handle) noexcept {
        const auto found = sound_finish_events.find(handle);
        if (found == sound_finish_events.end()) return;
        sound_finish_bytes -= found->second.bytes;
        sound_finish_events.erase(found);
    }
    bool queued_sound_completion(AudioHandle handle) const noexcept {
        return std::find(sound_completions.begin() + sound_completion_index,
                         sound_completions.end(), handle) != sound_completions.end();
    }
    void prune_collected_sound_finish() {
        for (auto it = sound_finish_events.begin(); it != sound_finish_events.end();) {
            const auto handle = it->first;
            ++it;
            if (!audio.contains(handle) && !queued_sound_completion(handle)) cancel_sound_finish(handle);
        }
    }
    void register_sound_finish(const ScriptTag& block) {
        require_audio_owner();
        if (reading_script_resource || audio_loading || consuming_sound_completions)
            throw std::logic_error("sound finish registration during resource reading or completion dispatch is unsupported");
        const auto id = block.parameters.find("id");
        if (id != block.parameters.end()) validate_sound_id(id->second, false);
        const auto handle = id == block.parameters.end() ? audio.default_handle() : audio.handle(id->second);
        // Registration owns the current object, never a future play by name.
        if (!handle) return;
        if (block.name == "delonsoundfinish") { cancel_sound_finish(*handle); return; }
        if (!audio.contains(*handle)) return;
        auto staged = block;
        if (staged.parameters.count("label") && !staged.parameters.count("file"))
            staged.parameters.emplace("file", script.selected_id());
        const auto bytes = validate_tag(staged);
        const auto found = sound_finish_events.find(*handle);
        const auto retained = sound_finish_bytes - (found == sound_finish_events.end() ? 0 : found->second.bytes);
        if ((found == sound_finish_events.end() && sound_finish_events.size() >= 1024)
            || bytes > 4 * 1024 * 1024 - retained)
            throw std::length_error("sound finish registration count/byte budget exceeded");
        SoundFinishEntry next{std::move(staged), bytes};
        static_assert(std::is_nothrow_move_constructible_v<SoundFinishEntry>
                      && std::is_nothrow_move_assignable_v<SoundFinishEntry>);
        sound_finish_events.insert_or_assign(*handle, std::move(next));
        sound_finish_bytes = retained + bytes;
    }
    void require_no_sound_finish_checkpoint() const {
        if (!sound_finish_events.empty() || sound_completion_index < sound_completions.size()
            || deferred_layer_events.size() || deferred_layer_events.replaying())
            throw std::logic_error("audio/playback checkpoint with sound finish registrations or delivery is unsupported");
    }
    void advance_sound_fades(std::uint32_t now) {
        audio.advance_fades(now);
        for (auto it = sound_finish_events.begin(); it != sound_finish_events.end();) {
            const auto handle = it->first;
            ++it;
            if (!queued_sound_completion(handle) && (!audio.contains(handle) || audio.info(handle).playing == 0))
                cancel_sound_finish(handle);
        }
    }
    std::vector<AudioHandle> pump_sound_completions() {
        require_audio_owner();
        if (reading_script_resource || loading_asb_program || audio_loading || consuming_sound_completions)
            throw std::logic_error("sound completion pump during resource/loading/dispatch is unsupported");
        if (sound_completion_index == sound_completions.size()) {
            sound_completions = audio.pump_completions();
            sound_completion_index = 0;
            sound_completions_reported = false;
        }
        // The retained batch survives a failed dispatch after AudioService has
        // cleared EOF. Consume each listener first so that errors cannot replay it.
        std::vector<AudioHandle> completed;
        if (!sound_completions_reported) {
            completed.assign(sound_completions.begin() + sound_completion_index,
                             sound_completions.end());
        } else {
            // A deferred handler must not prevent other real PCM EOFs from
            // reaching SoundInfo/wait consumers. Keep only undelivered listeners
            // and reserve their bounded capacity before consuming another batch.
            sound_completions.erase(sound_completions.begin(), sound_completions.begin() + sound_completion_index);
            sound_completion_index = 0;
            sound_completions.erase(std::remove_if(sound_completions.begin(), sound_completions.end(),
                [&](AudioHandle handle) { return !sound_finish_events.count(handle); }), sound_completions.end());
            sound_completions.reserve(1024);
            completed = audio.pump_completions();
            for (const auto handle : completed)
                if (sound_finish_events.count(handle)) sound_completions.push_back(handle);
        }
        consuming_sound_completions = true;
        struct Reset { bool& flag; ~Reset() { flag = false; } } reset{consuming_sound_completions};
        while (sound_completion_index < sound_completions.size()) {
            const auto handle = sound_completions[sound_completion_index];
            const auto found = sound_finish_events.find(handle);
            if (found != sound_finish_events.end() && layer_tween_sequence) {
                // An open collector has no established RewindStatus consumer.
                // Keep its older handle policy separate from event snapshots.
                sound_completions_reported = true;
                return completed;
            }
            if (found != sound_finish_events.end() && script.started()
                && (!layer_listener_dispatches_now() || script.dialog_active() || script.fullscreen_video_active())) {
                // Listener bool=true skips the Stage one-shot gates, but still
                // honors suppression. Copy at EOF, before retiring registration.
                if (!layer_events_suppressed) deferred_layer_events.push_block(found->second.block);
                cancel_sound_finish(handle);
                ++sound_completion_index;
                continue;
            }
            ++sound_completion_index;
            if (found == sound_finish_events.end()) continue;
            auto block = std::move(found->second.block);
            cancel_sound_finish(handle);
            // Ordinary playback may collect this inactive PCM object. The
            // retained event remains owned until delivery or explicit cancel.
            if (layer_events_suppressed) continue;
            if (!script.started())
                throw std::logic_error("sound finish event requires an owned running or waiting program");
            dispatch_mode_event(block);
        }
        sound_completions.clear();
        sound_completion_index = 0;
        sound_completions_reported = false;
        return completed;
    }
    static void validate_sound_id(std::string_view id, bool nonempty) {
        if ((nonempty && id.empty()) || id.size() > 256)
            throw std::invalid_argument("sound ID must be at most 256 printable ASCII bytes");
        for (const unsigned char byte : id)
            if (byte < 0x20 || byte > 0x7e)
                throw std::invalid_argument("sound ID must be printable ASCII without NUL");
    }
    static std::int32_t sound_integer(std::string_view value) {
        const auto start = value.find_first_not_of(" \t\n\r\f\v");
        if (start == value.npos) return 0;
        value.remove_prefix(start);
        if (value.front() == '+') {
            value.remove_prefix(1);
            if (value.empty() || value.front() < '0' || value.front() > '9') return 0;
        }
        std::int32_t result = 0;
        const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
        if (parsed.ec == std::errc::result_out_of_range)
            throw std::out_of_range("sound integer prefix exceeds int32");
        return parsed.ec == std::errc{} ? result : 0;
    }
    void play_sound(const ScriptTag& tag, bool retain_history = true, const ScriptTag* retained_source = nullptr) {
        require_audio_owner();
        if (audio_loading || loading_asb_program)
            throw std::logic_error("sound resource loading is not reentrant or allowed in the ASB loader");
        auto request = sound_play_request(tag, native_command_returns(), true);
        const bool default_sound = request.target == SoundPlayTarget::default_sound;
        // The retained map models ordinary CLua::Tag(false). Project-owned
        // event provenance does not establish the native internal save flag;
        // its retention/replay route remains outside this bounded consumer.
        const bool retain_se = retain_history && !default_sound && !tag.event_handler_command;
        const auto& saved_block = retained_source ? *retained_source : tag;
        const bool retain_default = retain_history && default_sound && !tag.event_handler_command;
        std::optional<ScriptTag> default_goal;
        if (retain_default && request.playback.loop) default_goal = saved_block;
        // The pinned debug-skip target bypasses playback entirely. Save-tag
        // bookkeeping is separate from PCM and full slot replay.
        if (debug_skip_target) {
            if (retain_se) saved_seplay.retain(request.id, saved_block, request.playback.loop);
            if (retain_default) saved_default_sound.swap(default_goal);
            return;
        }
        // Native immediate manager Stop retires the old object before replay IO.
        struct Loading { bool& active; ~Loading() { active = false; } } loading{audio_loading};
        audio_loading = true;
        std::optional<AudioHandle> secondary;
        if (default_sound) {
            if (const auto old = audio.secondary_handle()) {
                audio.fades()->cancel(*old);
                cancel_sound_finish(*old);
            }
            if (request.crossfade) {
                secondary = audio.begin_default_crossfade();
            } else {
                audio.retire_default_secondary();
                if (const auto old = audio.default_handle()) {
                    audio.fades()->cancel(*old);
                    cancel_sound_finish(*old);
                    audio.retire(*old);
                }
            }
        } else if (const auto old = audio.handle(request.id)) {
            audio.fades()->cancel(*old);
            cancel_sound_finish(*old);
            audio.retire(*old);
        }
        // Native SE skip suppression happens after stopping this id, before
        // resource IO. It does not suppress BGM or stop unrelated tracks.
        if (!default_sound && request.skippable && ordinary_skip_active(skip)) return;
        std::optional<ResolvedSoundResource> sound;
        std::string open_failure;
        try {
            if (request.file.empty()) throw SoundResourceNotFoundError("sound resource was not found");
            const auto key = magic_paths.resolve(request.file);
            if (!key) throw SoundResourceNotFoundError("sound resource was not found");
            sound = resolve_sound_resource(*resources, *key, audio_limits.output_sample_rate,
                request.playback.loop, audio_limits.decode, audio.preparation_budget(),
                SoundResourceContinuation::discover, SoundResourceStorage::playback);
        } catch (const SoundResourceDecodeError& error) {
            open_failure = error.what();
        } catch (const SoundResourceNotFoundError& error) {
            open_failure = error.what();
        }
        const auto stop_secondary = [&] {
        if (secondary) {
            if (request.playback.fade_in_ms) {
                audio.schedule_timed_stop(*audio.fades(), *secondary, request.playback.fade_in_ms);
            } else {
                audio.fades()->cancel(*secondary);
                cancel_sound_finish(*secondary);
                audio.retire(*secondary);
            }
        }
        };
        stop_secondary();
        if (!sound) {
            if (default_sound && !request.crossfade) audio.clear_default_handle();
            observe_runtime_diagnostic("sound_open_failed", request.file, open_failure, tag);
            return;
        }
        // Only the successful new PCM instance samples its real owner clock.
        // A fade tick, mixer cursor or a later same-name request is not its origin.
        const auto now = script_stepping ? std::uint64_t(script_now) : host->milliseconds();
        if (now > UINT32_MAX) throw std::out_of_range("sound playback start requires a nonwrapping uint32 clock");
        request.playback.start_time = static_cast<std::uint32_t>(now);
        // Allocate/check the ordinary saved command before publishing new PCM.
        // The selected old sound is already retired by the native Open order.
        auto retained = !retain_se ? std::optional<SavedSeCommands::Prepared>{}
            : std::optional<SavedSeCommands::Prepared>{saved_seplay.prepare(request.id, saved_block, request.playback.loop)};
        if (default_sound) audio.play_default(std::move(sound->pcm), request.playback, sound->source);
        else audio.play(request.id, std::move(sound->pcm), request.playback, sound->source);
        prune_collected_sound_finish();
        if (retained && !saved_seplay.commit(std::move(*retained))) std::terminate();
        if (retain_default) saved_default_sound.swap(default_goal);
    }
    void play_backlog_voice(const ScriptTag& voice) {
        // Validate the captured exact voice Block before changing owner state.
        (void)backlog_voice_request(voice, true);
        auto command = voice;
        command.name = "seplay";
        play_sound(command, false);
    }
    void control_default_sound(const ScriptTag& tag) {
        require_audio_owner();
        if (audio_loading || loading_asb_program)
            throw std::logic_error("default sound control during resource or ASB loading is unsupported");
        const auto request = default_sound_control_request(tag, native_command_returns());
        std::optional<ScriptTag> goal;
        if (!tag.event_handler_command && saved_default_sound && request.kind != DefaultSoundControlKind::stop) {
            goal = *saved_default_sound;
            const auto key = request.kind == DefaultSoundControlKind::gain ? "gain" : "pan";
            const auto field = tag.parameters.find(key);
            goal->parameters.insert_or_assign(key, field == tag.parameters.end() ? std::string{} : field->second);
            (void)validate_tag(*goal);
        }
        if (request.kind == DefaultSoundControlKind::stop && request.duration_ms == 0)
            if (const auto handle = audio.default_handle()) cancel_sound_finish(*handle);
        apply_default_sound_control(request, audio, *audio.fades());
        if (!tag.event_handler_command) saved_default_sound.swap(goal);
    }
    void control_se(const ScriptTag& tag) {
        require_audio_owner();
        if (audio_loading || loading_asb_program)
            throw std::logic_error("sound control during resource or ASB loading is unsupported");
        const bool stop = builtin_command_route(tag.name) == "sestop", gain = tag.name == "sefade";
        std::int32_t value = 0, duration = 0;
        for (const auto& field : tag.parameters) {
            if (field.first == "id") continue;
            if (event_routing_field(tag, field.first)) continue;
            if (field.first == "time") { duration = sound_integer(field.second); continue; }
            if (!stop && field.first == (gain ? "gain" : "pan")) {
                value = sound_integer(field.second);
                continue;
            }
            if (!native_command_returns())
                throw std::invalid_argument("SE control supports id, bounded time and its gain/pan field only");
        }
        const auto id = tag.parameters.find("id");
        const std::string_view name = id == tag.parameters.end() ? std::string_view{} : std::string_view(id->second);
        if (!native_command_returns() || !name.empty()) validate_sound_id(name, false);
        if (duration < 0)
            throw std::invalid_argument("SE controls require nonnegative time");
        auto curves = audio.fades();
        if (stop) {
            if (duration) {
                if (const auto handle = audio.handle(name))
                    audio.schedule_timed_stop(*curves, *handle, static_cast<std::uint32_t>(duration));
            } else {
                if (const auto handle = audio.handle(name)) {
                    curves->cancel(*handle);
                    cancel_sound_finish(*handle);
                }
                audio.retire_named(name);
            }
            // Ordinary CommandSestop clears its saved entry independently of
            // whether the named player still exists (Rev3294 0x6e36d8).
            if (!tag.event_handler_command) saved_seplay.erase(name);
            return;
        }
        const auto handle = audio.handle(name);
        if (!handle || !audio.contains(*handle)) return;
        const auto parameter = gain ? AudioFadeParameter::gain : AudioFadeParameter::pan;
        if (duration) {
            const auto current = audio.info(*handle);
            audio.fades()->schedule(*handle, parameter, gain ? current.gain : current.pan, value,
                                 static_cast<std::uint32_t>(duration));
            return;
        }
        audio.fades()->cancel(*handle, parameter);
        if (gain) audio.set_gain(*handle, value);
        else audio.set_pan(*handle, value);
    }
    void wait_se(const ScriptTag& tag, std::uint32_t now) {
        require_audio_owner();
        if (loading_asb_program) throw std::logic_error("sound wait during ASB loading is unsupported");
        for (const auto& field : tag.parameters)
            if (field.first != "se" && field.first != "time" && field.first != "input"
                && field.first != "scenario" && field.first != "video" && !event_routing_field(tag, field.first))
                { if (!command_log_and_return) throw std::invalid_argument("unsupported sound wait field"); }
        script.validate_step_clock(now);
        const auto& name = tag.parameters.at("se");
        validate_sound_id(name, false);
        const auto source = tag;
        WaitReasons reasons;
        WaitCommandConsumers consumers;
        consumers.status = [this] { return script.status(); };
        consumers.resolve_sound = [this](std::string_view id) -> std::optional<std::uint64_t> {
            const auto handle = audio.handle(id);
            return handle && audio.contains(*handle) ? handle : std::nullopt;
        };
        consumers.sound_start_time = [this](const WaitSoundTarget& target) -> std::optional<std::uint32_t> {
            if (!audio.contains(target.channel)) return std::nullopt;
            const auto start = audio.start_time(target.channel);
            if (!start) throw std::logic_error("sound-relative wait requires the actual playback start clock");
            return start;
        };
        consumers.publish_status = [this, &reasons, now, &source](std::int32_t requested) {
            if (reasons.time) script.wait_timer(reasons.deadline, requested == 1 ? 1 : 0, now);
            else script.wait_sound(reasons.sound_target.name, reasons.sound_target.channel,
                                   requested == 1 ? 1 : 0, now);
            publish_wait_status(requested, source);
        };
        consume_wait_command(source, {now, skip, debug_skip_target}, reasons,
                             text_layers.actual_timeline(), consumers);
    }
    FontRestoreResult restore_font(std::string_view prefix) {
        require_font_owner();
        const auto index_key = magic_paths.resolve(std::string(prefix) + "index.dat");
        if (!index_key) throw std::invalid_argument("font-cache prefix has no matching resource alias");
        if (index_key->size() < 9 || index_key->compare(index_key->size() - 9, 9, "index.dat") != 0)
            throw std::invalid_argument("expanded font prefix must preserve the index.dat suffix");
        return font_cache.restore(*resources, std::string_view(*index_key).substr(0, index_key->size() - 9));
    }
    void require_input_mutation() const {
        require_input_owner();
        if (running || slot_reconstruction || loading_asb_program || editing_layer_state)
            throw std::logic_error("external input mutation during execution/loading is unsupported");
    }
    const InputSnapshot& touch_input() const noexcept {
        if (slot_input_baseline_active && host->input().frame_number==slot_input_baseline.frame_number)
            return slot_input_baseline;
        return input_controller.owns_touches() ? input_controller.input() : host->input();
    }
    const InputSnapshot& pointer_input() const noexcept {
        if (slot_input_baseline_active && host->input().frame_number==slot_input_baseline.frame_number)
            return slot_input_baseline;
        return input_controller.owns_pointer() ? input_controller.input() : host->input();
    }
    bool effective_key(std::int32_t key, KeyQuery query) const {
        if (script.dialog_active()) return false;
        bool result;
        if (key >= 0 && key < 320 && (key_overrides[std::size_t(key)] & 0x3f)) {
            const unsigned shift = query == KeyQuery::push ? 1 : query == KeyQuery::down ? 2
                : query == KeyQuery::down_edge ? 3 : query == KeyQuery::up_edge ? 4 : 5;
            result = (key_overrides[std::size_t(key)] >> shift) & 1;
        } else if (key_input.owns(key)) result = key_input.query(key, query);
        else {
            // Pointer ownership does not claim unrelated Host keys. Preserve
            // the existing restored input baseline until its Host frame ends.
            const auto& unclaimed = slot_input_baseline_active
                && host->input().frame_number == slot_input_baseline.frame_number
                ? slot_input_baseline : host->input();
            result = query_key(unclaimed, key, query) || input_controller.query_generated(key, query);
        }
        return result || (key == 1 && effective_key(0x8a, query));
    }
    bool invalid_drag_sample() const noexcept {
        return &pointer_input() == &input_controller.input() && input_controller.pointer_invalidated();
    }
    void revoke_touch_release() noexcept {
        if (touch_release.held) input_controller.finish_deferred_clear();
        touch_release = {};
        input_controller.revoke_plain_tap();
    }
    bool tap_handler() const {
        if (!rebuild_options.pc_touch_compat || !input_controller.plain_tap()
            || !script_frame || touch_release.targets.empty()) return false;
        for (const auto& frame : command_frames) {
            if (!frame.event_handler_command) continue;
            const auto key = frame.parameters.find("key");
            if (key != frame.parameters.end() && (key->second == "1" || key->second == "138")) return true;
            const auto id = frame.parameters.find("id");
            if (id != frame.parameters.end()) {
                const auto layer = layers.lookup(id->second);
                if (layer && touch_release.targets.count(layer->id)) return true;
            }
        }
        return false;
    }
    bool touch_timer_live() const {
        return touch_release.deadline && script.status() == 1 && script.time_wait()
            && script.deadline() == touch_release.deadline && !script.sound_wait() && !script.video_wait()
            && script.text_wait() == ScriptTextWait::none && !automode.active && !scene_transition
            && !script.scene_transition_active() && !script.dialog_active() && !has_fullscreen_video()
            && !slot_reconstruction && !restoring_bows_transaction;
    }
    void advance_touch_release() {
        const bool hold = input_controller.pending_tap_clear() && touch_timer_live()
            && !touch_release.targets.empty();
        input_controller.after_key_advance(hold);
        touch_release.held = hold;
        if (!hold && !input_controller.plain_tap()) touch_release = {};
    }
    bool same_touch_targets(const std::vector<SceneNodeId>& order) const {
        // A PC control can have several overlapping hover listeners. Check
        // the same scene identities already collected for this event stage.
        constexpr auto out = static_cast<unsigned>(LayerEventType::rollout);
        std::size_t matched = 0;
        for (const auto id : order) {
            if (!native_layer_events.producer_active(id)) continue;
            const auto holder = native_layer_events.holder(id);
            if (!holder) continue;
            const auto listeners = holder->read();
            if (listeners->state.draggable || !listeners->state.enabled[out] || !listeners->callbacks[out]
                || !native_layer_visible(id) || layer_scene.node(id).kind == SceneNodeKind::group || !native_layer_hit(id)) continue;
            const auto entry = touch_release.targets.find(id);
            if (entry == touch_release.targets.end() || !listeners->state.previous_hit
                || entry->second.holder.lock() != holder || entry->second.rollout.lock() != listeners->callbacks[out])
                return false;
            ++matched;
        }
        return matched == touch_release.targets.size();
    }
    void prepare_key_input_phase() {
        if (key_input_phase_ready) return;
        if (key_input_used) {
            if (script_frame && !rebuild_options.host_drives_touch_clock && input_controller.owns_touches())
                input_controller.advance(script_now);
            key_input.advance();
            advance_touch_release();
            for (auto& entry : key_overrides) entry &= ~std::uint64_t(0x3f);
        }
        key_input_phase_ready = true;
    }
    void record(std::string_view code, std::string_view path, std::string_view message,
                const ScriptTag* request = nullptr,
                ScriptDiagnosticOrigin origin = ScriptDiagnosticOrigin::unknown) {
        if (diagnostics.size() == maximum_diagnostics) { ++dropped; return; }
        diagnostics.push_back({std::string(code), std::string(path), std::string(message.substr(0, 2048)),
                               observe_commands ? (request ? std::optional<CommandObservation>(observe_command(*request, 0))
                                                            : last_command_observation) : std::nullopt, origin});
    }
    bool native_command_returns() const noexcept {
        return command_error_policy == CommandErrorPolicy::log_and_return;
    }
    void observe_runtime_diagnostic(std::string_view code, std::string_view path,
                                    std::string_view message, const ScriptTag& request) {
        if (command_warnings.size() < maximum_diagnostics)
            command_warnings.push_back({std::string(code), std::string(path), std::string(message.substr(0, 2048)),
                observe_commands ? std::optional<CommandObservation>(observe_command(request, 0)) : std::nullopt});
        else if (dropped_command_warnings != SIZE_MAX) ++dropped_command_warnings;
        write_host_log(1, message);
    }
    void read_resource(std::string_view path) {
        const auto key = magic_paths.resolve(path);
        resource_bytes = key ? resources->read(*key) : std::nullopt;
        if (resource_bytes && resource_bytes->size() > maximum_script_bytes)
            throw std::length_error("resource exceeds prototype 8 MiB read limit");
    }
    bool contains_resource(std::string_view path) const {
        const auto key = magic_paths.resolve(path);
        return key && resources->contains(*key);
    }
    bool prepare_include(std::string_view path, bool* missing = nullptr) {
        if (missing) *missing = false;
        const auto resolved = magic_paths.resolve(path);
        if (!resolved) {
            if (missing) *missing = true;
            record("resource_not_found", path, "Lua resource alias is not registered"); return false;
        }
        const auto& key = *resolved;
        if (std::any_of(frames.begin(), frames.end(), [&](const auto& item) { return item.path == key; })) {
            record("include_cycle", key, "resource is already active in the include chain", nullptr,
                   ScriptDiagnosticOrigin::include_resource); return false;
        }
        if (frames.size() >= maximum_include_depth) {
            record("include_depth", key, "prototype include depth limit is 32", nullptr,
                   ScriptDiagnosticOrigin::include_resource); return false;
        }
        auto bytes = resources->read(key);
        if (!bytes) {
            if (missing) *missing = true;
            record("resource_not_found", key, "Lua resource was not found in explicit mounts", nullptr,
                   ScriptDiagnosticOrigin::include_resource); return false;
        }
        if (bytes->size() > maximum_script_bytes) {
            record("resource_too_large", key, "prototype Lua resource exceeds 8 MiB", nullptr,
                   ScriptDiagnosticOrigin::include_resource); return false;
        }
        if (!bytes->empty() && static_cast<unsigned char>((*bytes)[0]) == 0x1b) {
            record("unsupported_bytecode", key, "prototype accepts Lua source text, not binary bytecode", nullptr,
                   ScriptDiagnosticOrigin::include_resource); return false;
        }
        frames.push_back({key, std::move(*bytes), "@" + key});
        return true;
    }
    int retain_lua_reference(lua_State* state) {
        const int reference=luaL_ref(state,LUA_REGISTRYINDEX);
        if(reference>=0)try {
            if(lua_context->callback_charsets.size()>=512 && !lua_context->callback_charsets.count(reference))
                throw std::length_error("Lua callback source scopes exceed the reference bound");
            lua_context->callback_charsets.insert_or_assign(reference,lua_context->declared_charset);
        } catch(...) {luaL_unref(state,LUA_REGISTRYINDEX,reference);throw;}
        return reference;
    }
    void release_lua_reference(lua_State* state,int reference) noexcept {
        if (reference < 0) return;
        if (bows_held_lua_filters
            && std::find(bows_held_lua_filters, bows_held_lua_filters + 3, reference) != bows_held_lua_filters + 3)
            return;
        lua_context->callback_charsets.erase(reference);
        luaL_unref(state,LUA_REGISTRYINDEX,reference);
    }
    EngineCharset lua_reference_charset(int reference) const noexcept {
        const auto found=lua_context->callback_charsets.find(reference);
        return found==lua_context->callback_charsets.end() ? lua_context->declared_charset : found->second;
    }
    void execute(std::string_view source, const char* chunk_name, bool* compiled = nullptr,
                 bool internal_loader = false,EngineCharset source_charset=EngineCharset::utf8) {
        LuaCharsetScope charset_scope(*lua_context,source_charset);
        if (running && !internal_loader) throw std::logic_error("Runtime execution is not reentrant");
        if (source.size() > maximum_script_bytes) throw std::length_error("Lua source exceeds 64 MiB");
        if (!source.empty() && static_cast<unsigned char>(source[0]) == 0x1b)
            throw std::invalid_argument("prototype accepts Lua source text, not binary bytecode");
        const int base = lua_gettop(lua);
        const auto frame_base = frames.size();
        const bool was_running = running;
        running = true;
        try {
            int status = luaL_loadbuffer(lua, source.data(), source.size(), chunk_name ? chunk_name : "selenis");
            if (compiled) *compiled = status == 0;
            if (status == 0) status = lua_pcall(lua, 0, 0, 0);
            if (status != 0) {
                const char* value = lua_type(lua, -1) == LUA_TSTRING ? lua_tostring(lua, -1) : nullptr;
                throw std::runtime_error(value ? value : "non-string Lua error");
            }
        } catch (...) {
            lua_settop(lua, base); frames.resize(frame_base); running = was_running; throw;
        }
        lua_settop(lua, base); frames.resize(frame_base); running = was_running;
    }
    IetDocument decode_iet_program(std::string_view bytes, std::string_view key) {
        return native_iet_parser ? native_iet_parser->parse(bytes, key) : decode_iet(bytes, key);
    }
    void publish_iet_warnings(const std::vector<IetWarning>& warnings, std::string_view key) {
        for (const auto& warning : warnings) {
            const auto detail = engine_to_utf8(script_charset, warning.message, {16 * 1024,16 * 1024});
            const auto line = std::to_string(warning.line);
            record(warning.code, key, "line " + line + ": " + detail);
            write_host_log(1, std::string(key) + "(" + line + "): " + detail);
        }
    }
    bool prepare_implicit_program(std::string& logical_id) {
        const bool was_running = running;
        running = true; reading_script_resource = true;
        try {
            std::optional<std::string> key;
            std::optional<std::string> bytes;
            auto candidate = logical_id;
            for (int attempt = 0; attempt != 2; ++attempt) {
                key = magic_paths.resolve(candidate);
                bytes = key ? read_resource_file(*resources, *key) : std::nullopt;
                if (bytes) break;
                candidate = logical_id + ".iet";
            }
            if (!bytes) {
                reading_script_resource = false; running = was_running;
                return false;
            }
            logical_id = candidate;
            auto pending = std::make_unique<PendingScriptLoad>();
            pending->logical_id = candidate;
            pending->provider_key = *key;
            pending->chunk_name = "@" + *key;
            pending->asb = bytes->size() >= 5 && bytes->compare(0, 3, "ASB") == 0 && (*bytes)[4] == 0;
            if (pending->asb) {
                auto document = decode_asb(*bytes, *key, asb_identifier_policy);
                pending->blocks = std::move(document.blocks);
                pending->labels = std::move(document.labels);
            } else {
                auto document = decode_iet_program(*bytes, *key);
                pending->blocks = std::move(document.blocks);
                pending->labels = std::move(document.labels);
                pending->warnings = std::move(document.warnings);
            }
            for (std::size_t index = 0; index < pending->blocks.size(); ++index) {
                auto& block = pending->blocks[index];
                if (block.name != "lua") continue;
                auto body = block.parameters.try_emplace("script", "").first;
                pending->bodies.emplace_back(index, std::move(body->second));
                body->second.clear(); block.loader_lua_complete = true;
            }
            script.check_program(candidate, pending->blocks, pending->labels);
            pending_script_load = std::move(pending);
            reading_script_resource = false; running = was_running;
            return true;
        } catch (...) {
            reading_script_resource = false; running = was_running;
            throw;
        }
    }
    bool ensure_script_program(std::string& logical_id) {
        if (script.program_size(logical_id)) return true;
        const auto appended = logical_id + ".iet";
        if (script.program_size(appended)) { logical_id = appended; return true; }
        if (logical_id.empty()) return false;
        if (reading_script_resource || loading_asb_program || pending_script_load)
            throw std::logic_error("nested uncached script loading is unsupported");
        if (!prepare_implicit_program(logical_id)) return false;
        loading_asb_program = true;
        try {
            for (const auto& body : pending_script_load->bodies) {
                bool compiled = false;
                try { execute(body.second, pending_script_load->chunk_name.c_str(), &compiled, true,
                    pending_script_load->blocks.at(body.first).string_charset); }
                catch (const std::runtime_error& error) {
                    const auto line = std::to_string(pending_script_load->blocks[body.first].line);
                    const auto detail = std::string(error.what()).substr(0, 2000);
                    record(compiled ? (pending_script_load->asb ? "asb_lua_runtime_error" : "iet_lua_runtime_error")
                                    : (pending_script_load->asb ? "asb_lua_compile_error" : "iet_lua_compile_error"),
                           pending_script_load->provider_key, "line " + line + ": " + detail);
                    write_host_log(1, pending_script_load->logical_id + "(" + line + "): [Lua] " + detail);
                }
            }
            script.register_program(std::move(pending_script_load->logical_id),
                                    std::move(pending_script_load->blocks),
                                    std::move(pending_script_load->labels));
            publish_iet_warnings(pending_script_load->warnings, pending_script_load->provider_key);
            pending_script_load.reset(); loading_asb_program = false;
            return true;
        } catch (...) {
            pending_script_load.reset(); loading_asb_program = false;
            throw;
        }
    }
    static Impl& context(lua_State* state) {
        auto* binding = static_cast<LuaContext*>(lua_touserdata(state, lua_upvalueindex(1)));
        if (binding->target->restore_preparing)
            throw std::logic_error("joint bootstrap permits pure Lua definitions only");
        return *binding->target;
    }
    static Impl& engine(lua_State* state) {
        auto** pointer = static_cast<LuaContext**>(luaL_checkudata(state, 1, engine_type));
        if (*pointer != lua_touserdata(state, lua_upvalueindex(1))) luaL_error(state, "foreign engine receiver");
        return context(state);
    }
    static std::string_view string_arg(lua_State* state, int index) {
        if (lua_type(state, index) != LUA_TSTRING) luaL_error(state, "expected a string");
        std::size_t size = 0;
        const char* value = lua_tolstring(state, index, &size);
        return {value, size};
    }
    template<int (*Callback)(lua_State*)>
    static int safe(lua_State* state) noexcept {
        char message[512]{};
        try { return Callback(state); }
        catch (const std::exception& error) {
            std::snprintf(message, sizeof(message), "Selenis: %s", error.what());
        }
        catch (...) { std::snprintf(message, sizeof(message), "Selenis: native callback failed"); }
        return luaL_error(state, "%s", message);
    }
    void function(const char* name, lua_CFunction callback) {
        lua_pushlightuserdata(lua, lua_context.get());
        lua_pushcclosure(lua, callback, 1);
        lua_setfield(lua, -2, name);
    }
    template<int Count, int (*Callback)(lua_State*)>
    static int host_count(lua_State* state) {
        if (lua_gettop(state) != Count)
            return luaL_error(state, "engine binding requires exactly %d explicit arguments", Count - 1);
        (void)engine(state);
        return Callback(state);
    }
    template<int Count, int (*Callback)(lua_State*)>
    void host_function(const char* name) {
        function(name, safe<host_count<Count, Callback>>);
    }
    int trampoline(lua_CFunction callback) {
        lua_pushlightuserdata(lua, lua_context.get()); lua_pushcclosure(lua, callback, 1);
        return luaL_ref(lua, LUA_REGISTRYINDEX);
    }
    static void text(lua_State* state, const char* name, const char* value) {
        lua_pushstring(state, value); lua_setfield(state, -2, name);
    }
    static void boolean(lua_State* state, const char* name, bool value) {
        lua_pushboolean(state, value); lua_setfield(state, -2, name);
    }
    static void number(lua_State* state, const char* name, lua_Number value) {
        lua_pushnumber(state, value); lua_setfield(state, -2, name);
    }
    static void point(lua_State* state, const Point& value) {
        lua_createtable(state, 0, 2);
        number(state, "x", value.x); number(state, "y", value.y);
    }
    static std::string_view c_string_prefix(std::string_view value) noexcept {
        return value.substr(0, value.find('\0'));
    }
    static std::string script_path_utf8(std::string_view path, EngineCharset charset) {
        // Resource providers use UTF8 keys. Convert before MagicPaths/resource_key
        // can interpret a CP932 trail byte as a standalone path separator.
        path = c_string_prefix(path);
        if (path.size() > 1024) throw std::length_error("script resource path exceeds project bound");
        return engine_to_utf8(charset, path, {1024, 4096});
    }
    static int empty_host_object(lua_State* state) {
        lua_rawgeti(state, LUA_REGISTRYINDEX, LUA_REFNIL);
        return 1;
    }
    static int now(lua_State* state) {
        lua_pushnumber(state, mask_milliseconds(engine(state).host->milliseconds())); return 1;
    }
    static int set_log_filter(lua_State* state) {
        auto& self = engine(state);
        if (lua_type(state, 2) != LUA_TFUNCTION) {
            self.record("invalid_argument", "", "setLogFilter expects a function");
            self.write_direct_lua_log(state, 1,
                u8"setLogFilter\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059"); return 0;
        }
        lua_pushvalue(state, 2);
        const int replacement = self.retain_lua_reference(state);
        const int old = self.log_filter; self.log_filter = replacement;
        if (old != LUA_NOREF) self.release_lua_reference(state, old);
        return 0;
    }
    static int log_filter_operation(lua_State* state) {
        auto& self = context(state);
        lua_rawgeti(state, LUA_REGISTRYINDEX, self.log_filter);
        lua_rawgeti(state, LUA_REGISTRYINDEX, self.engine_reference);
        const auto& message = self.log_frames.back().message;
        lua_pushlstring(state, message.data(), message.size());
        lua_call(state, 2, 1);
        if (lua_type(state, -1) != LUA_TNUMBER)
            throw std::invalid_argument("log filter must return a finite int32 number");
        lua_pushinteger(state, normalize_key_number(lua_tonumber(state, -1))); return 1;
    }
    void emit_log_current(bool filtered) {
        auto& entry = log_frames.back();
        if (!log_options.accepts(entry.level)) return;
        std::exception_ptr deferred_sink_error;
        if (filtered && log_filter != LUA_NOREF) {
            const int base = lua_gettop(lua);
            LuaCharsetScope charset_scope(*lua_context,lua_reference_charset(log_filter));
            lua_rawgeti(lua, LUA_REGISTRYINDEX, log_filter_trampoline);
            const int status = lua_pcall(lua, 0, 1, 0);
            const bool blocked = status == 0 && lua_tointeger(lua, -1) != 0;
            if (status != 0) {
                scratch.assign(lua_type(lua, -1) == LUA_TSTRING ? string_arg(lua, -1) : "non-string log filter error");
                const int previous = log_filter; log_filter = LUA_NOREF;
                release_lua_reference(lua, previous);
                record("log_filter_error", "", scratch);
            }
            lua_settop(lua, base);
            if (blocked) return;
            if (status != 0 && log_options.accepts(1)) {
                log_frames.push_back({1, "Log filter error: " + scratch.substr(0, 2048), LogOrigin::host});
                try { emit_log_current(false); }
                catch (...) { deferred_sink_error = std::current_exception(); }
                log_frames.pop_back();
            }
        }
        entry.message.push_back('\n');
        log_buffer.append(entry);
        if (log_sink) log_sink(entry);
        if (deferred_sink_error) std::rethrow_exception(deferred_sink_error);
    }
    static int debug_log(lua_State* state) {
        auto& self = engine(state);
        if (!self.log_options.enabled) return 0;
        if (self.log_frames.size() >= 32) throw std::length_error("log nesting exceeds 32");
        self.log_frames.emplace_back(LogEntry{0, {}, LogOrigin::debug});
        auto& entry = self.log_frames.back();
        bool raw = false;
        if (lua_type(state, 2) == LUA_TSTRING) entry.message = log_c_string(string_arg(state, 2));
        else if (lua_type(state, 2) == LUA_TTABLE) {
            std::size_t fields = 0;
            lua_pushnil(state);
            while (lua_next(state, 2)) {
                if (++fields > 256) throw std::length_error("debug field count exceeds 256");
                int field = -1, expected = LUA_TNONE;
                if (lua_type(state, -2) == LUA_TSTRING) {
                    const auto key = c_string_prefix(string_arg(state, -2));
                    if (key == "level") { field = 0; expected = LUA_TNUMBER; }
                    else if (key == "data") { field = 1; expected = LUA_TSTRING; }
                    else if (key == "raw") { field = 2; expected = LUA_TBOOLEAN; }
                }
                if (field >= 0) {
                    lua_pushvalue(state, -2); lua_gettable(state, 2);
                }
                if (field < 0 || lua_type(state, -1) != expected) {
                    self.write_direct_lua_log(state, 1,
                        u8"debug\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059");
                    return 0;
                }
                if (field == 0) entry.level = normalize_key_number(lua_tonumber(state, -1));
                else if (field == 1) entry.message = log_c_string(string_arg(state, -1));
                else raw = lua_toboolean(state, -1) != 0;
                lua_pop(state, 2);
            }
        } else {
            self.write_direct_lua_log(state, 1,
                u8"debug\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059");
            return 0;
        }
        if (entry.level < 0 || entry.level > 3) throw std::invalid_argument("debug level must be from 0 to 3");
        if (!self.log_options.accepts(entry.level)) return 0;
        if (!raw) self.prepend_lua_log_source(state, entry);
        self.emit_log_current(false); return 0;
    }
    void prepend_lua_log_source(lua_State* state, LogEntry& entry) {
        lua_Debug caller{};
        for (int depth = 1; depth <= 32 && lua_getstack(state, depth, &caller); ++depth) {
            if (!lua_getinfo(state, "Sl", &caller)) continue;
            if (caller.what && caller.what[0] == 'C') continue;
            break;
        }
        scratch = debug_log_prefix(caller.source ? caller.source : "", caller.currentline);
        entry.message.insert(0, scratch);
    }
    void write_direct_lua_log(lua_State* state, std::int32_t level, std::string_view message) {
        if (!log_options.accepts(level)) return;
        if (log_frames.size() >= 32) throw std::length_error("log nesting exceeds 32");
        log_frames.push_back({level, log_c_string(message), LogOrigin::host});
        prepend_lua_log_source(state, log_frames.back());
        emit_log_current(false);
    }
    static int set_http_response(lua_State* state) {
        auto& self = engine(state);
        if (lua_gettop(state) != 2)
            throw std::invalid_argument("setHttpResponse expects one explicit argument");
        if (lua_type(state, 2) == LUA_TSTRING) self.http.set_response(string_arg(state, 2));
        else {
            self.record("invalid_argument", "setHttpResponse", "setHttpResponse expects a string");
            self.write_direct_lua_log(state, 1,
                u8"setHttpResponse\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059");
        }
        return 0;
    }
    // These entries reproduce an unsupported-platform diagnostic, not an OS service.
    template<int Method> static int platform_diagnostic(lua_State* state) {
        auto& self = engine(state);
        constexpr const char* names[] = {"writeClipboard", "setUseGlobalCapture", "callShellExecute", "getWindowHandle", "callOeAPI", "initNis", "dumpMemoryStatus"};
        constexpr const char* unsupported[] = {
            u8"writeClipboard\u306fWindows\u306e\u307f\u3092\u30b5\u30dd\u30fc\u30c8\u3057\u307e\u3059",
            u8"setUseGlobalCapture\u306fWindows\u306e\u307f\u3092\u30b5\u30dd\u30fc\u30c8\u3057\u307e\u3059",
            u8"callShellExecute\u306fWindows\u306e\u307f\u3092\u30b5\u30dd\u30fc\u30c8\u3057\u307e\u3059",
            u8"getWindowHandle\u306fWindows\u306e\u307f\u3092\u30b5\u30dd\u30fc\u30c8\u3057\u307e\u3059",
            u8"callOeAPI\u306fSwitch\u306e\u307f\u3092\u30b5\u30dd\u30fc\u30c8\u3057\u307e\u3059",
            u8"initNis\u306fWindows\u306e\u307f\u3092\u30b5\u30dd\u30fc\u30c8\u3057\u307e\u3059",
            u8"dumpMemoryStatus\u306fVita\u306e\u307f\u3092\u30b5\u30dd\u30fc\u30c8\u3057\u307e\u3059"};
        constexpr const char* invalid[] = {
            u8"writeClipboard\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059",
            u8"setUseGlobalCapture\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059",
            u8"callShellExecute\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059", "",
            u8"callOeAPI\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059",
            u8"initNis\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059", ""};
        constexpr int types[] = {LUA_TSTRING, LUA_TBOOLEAN, LUA_TTABLE, LUA_TNONE, LUA_TTABLE, LUA_TNUMBER, LUA_TNONE};
        constexpr bool no_argument = Method == 3 || Method == 6;
        constexpr int arguments = no_argument ? 1 : 2;
        if (lua_gettop(state) != arguments)
            throw std::invalid_argument("platform diagnostic expects its exact receiver/argument count");
        const bool valid = no_argument || lua_type(state, 2) == types[Method];
        self.record(valid ? "unsupported_platform_service" : "invalid_platform_service_argument",
                    names[Method], valid ? "reference Android diagnostic only; no platform service backend"
                                         : "argument type rejected by the reference Android diagnostic branch");
        self.write_direct_lua_log(state, valid ? 2 : 1, valid ? unsupported[Method] : invalid[Method]);
        if constexpr (Method == 2 || Method == 3 || Method == 5 || Method == 6) return empty_host_object(state);
        return 0;
    }
    template<int (*Callback)(lua_State*), int Results = 0>
    static int log_boundary(lua_State* state) {
        auto& self = context(state);
        const auto frames = self.log_frames.size();
        const int arguments = lua_gettop(state);
        if (!lua_checkstack(state, arguments + 3)) throw std::runtime_error("log Lua stack limit exceeded");
        lua_pushlightuserdata(state, self.lua_context.get()); lua_pushcclosure(state, safe<Callback>, 1);
        for (int index = 1; index <= arguments; ++index) lua_pushvalue(state, index);
        const int status = lua_pcall(state, arguments, Results, 0);
        self.log_frames.resize(frames);
        if (status != 0) return lua_error(state);
        return Results;
    }
    static int host_log_operation(lua_State* state) { context(state).emit_log_current(true); return 0; }
    void write_host_log(std::int32_t level, std::string_view message) {
        if (reading_script_resource) throw std::logic_error("Lua log dispatch during script resource reading is unsupported");
        if (level < 0 || level > 3) throw std::invalid_argument("log level must be from 0 to 3");
        if (!log_options.accepts(level)) return;
        if (log_frames.size() >= 32) throw std::length_error("log nesting exceeds 32");
        const auto frames = log_frames.size();
        log_frames.push_back({level, log_c_string(message), LogOrigin::host});
        const int base = lua_gettop(lua);
        const bool was_running = running; running = true;
        lua_rawgeti(lua, LUA_REGISTRYINDEX, host_log_trampoline);
        const int status = lua_pcall(lua, 0, 0, 0);
        log_frames.resize(frames); running = was_running;
        if (status != 0) {
            scratch.assign(lua_type(lua, -1) == LUA_TSTRING ? string_arg(lua, -1) : "non-string log error");
            lua_settop(lua, base); throw std::runtime_error(scratch);
        }
        lua_settop(lua, base);
    }
    static int mouse(lua_State* state) {
        point(state, engine(state).pointer_input().mouse); return 1;
    }
    static int touches(lua_State* state) {
        const auto& input = engine(state).touch_input();
        lua_newtable(state);
        for (const auto& item : input.touches) {
            lua_pushnumber(state, item.first); point(state, item.second); lua_rawset(state, -3);
        }
        return 1;
    }
    static int touch_count(lua_State* state) {
        lua_pushinteger(state, engine(state).touch_input().touch_count); return 1;
    }
    static int frame_number(lua_State* state) {
        lua_pushnumber(state, mask_frame_number(engine(state).host->input().frame_number)); return 1;
    }
    static int random(lua_State* state) {
        auto& self = engine(state);
        if (lua_gettop(state) != 1)
            return luaL_error(state, "random expects no arguments after the engine receiver");
        const auto value = self.random_generator.next();
        lua_pushinteger(state, value); return 1;
    }
    template<KeyQuery Query>
    static int key(lua_State* state) {
        auto& self = engine(state);
        self.require_input_owner();
        if (lua_type(state, 2) != LUA_TNUMBER) {
            constexpr const char* invalid[] = {
                u8"isPush\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059",
                u8"isDown\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059",
                u8"isDownEdge\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059",
                u8"isUpEdge\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059",
                u8"isDecide\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059"};
            self.write_direct_lua_log(state, 1, invalid[static_cast<std::size_t>(Query)]);
            return empty_host_object(state);
        }
        const auto number = normalize_key_number(lua_tonumber(state, 2));
        lua_pushboolean(state, self.effective_key(number, Query)); return 1;
    }
    static int override_key(lua_State* state) {
        auto& self = engine(state);
        self.require_input_owner();
        if (lua_type(state, 2) != LUA_TTABLE) {
            self.write_direct_lua_log(state, 1,
                u8"overrideKey\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059"); return 0;
        }
        std::int32_t key = -1, status = -1;
        lua_pushnil(state);
        while (lua_next(state, 2)) {
            if (lua_type(state, -2) == LUA_TSTRING && lua_type(state, -1) == LUA_TNUMBER) {
                const auto field = c_string_prefix(string_arg(state, -2));
                if (field == "key") key = normalize_key_number(lua_tonumber(state, -1));
                else if (field == "status") status = normalize_key_number(lua_tonumber(state, -1));
            }
            lua_pop(state, 1);
        }
        if (key < -1 || key >= 320) {
            self.write_direct_lua_log(state, 1,
                u8"overrideKey\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059"); return 0;
        }
        const auto apply = [status](std::uint64_t& entry) {
            if (status == -1) entry &= ~std::uint64_t(0x3f);
            else entry = (std::uint32_t(status) & 0x3e) | 1;
        };
        if (key == -1) for (auto& entry : self.key_overrides) apply(entry);
        else apply(self.key_overrides[std::size_t(key)]);
        return 0;
    }
    template<bool Flick> static int touch_number_setting(lua_State* state) {
        auto& self = engine(state);
        self.require_input_owner();
        if (lua_type(state, 2) != LUA_TNUMBER) {
            self.write_direct_lua_log(state, 1, Flick
                ? u8"setFlickSensitivity\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059"
                : u8"setUseMultiTouch\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059");
            return 0;
        }
        const auto value = normalize_key_number(lua_tonumber(state, 2));
        if constexpr (Flick) self.input_controller.set_flick_sensitivity(value);
        else self.input_controller.set_multi_touch_limit(value);
        return 0;
    }
    static int touch_hold_setting(lua_State* state) {
        auto& self = engine(state);
        self.require_input_owner();
        if (lua_type(state, 2) != LUA_TBOOLEAN) {
            self.write_direct_lua_log(state, 1,
                u8"setUseTouchHold\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059"); return 0;
        }
        self.input_controller.set_use_touch_hold(lua_toboolean(state, 2) != 0);
        return 0;
    }
    static int file(lua_State* state) {
        auto& self = engine(state);
        if (lua_type(state, 2) != LUA_TSTRING) {
            self.record("invalid_argument", "", "file expects a resource path string");
            self.write_direct_lua_log(state, 1,
                u8"file\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059");
            return empty_host_object(state);
        }
        const auto path = c_string_prefix(string_arg(state, 2));
        // Optional image-size probes can use an empty filename. Treat it as a
        // missing resource in gameplay; keep the provider's path admission and
        // the strict embedding unchanged.
        if (path.empty() && self.native_command_returns()) self.resource_bytes.reset();
        else self.read_resource(path);
        if (!self.resource_bytes) {
            self.write_direct_lua_log(state, 1,
                u8"\u6307\u5b9a\u3055\u308c\u305f\u30d5\u30a1\u30a4\u30eb\u304c\u898b\u3064\u304b\u308a\u307e\u305b\u3093");
            return empty_host_object(state);
        }
        self.return_frames.push_back(std::move(*self.resource_bytes));
        return push_owned_return(state);
    }
    static int exists(lua_State* state) {
        auto& self = engine(state);
        if (lua_type(state, 2) != LUA_TSTRING) {
            self.record("invalid_argument", "", "isFileExists expects a resource path string");
            self.write_direct_lua_log(state, 1,
                u8"isFileExists\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059");
            return empty_host_object(state);
        }
        const bool found = self.contains_resource(c_string_prefix(string_arg(state, 2)));
        lua_pushboolean(state, found); return 1;
    }
    template<bool Async> static int bind_surface(lua_State* state) {
        auto& self = engine(state);
        self.require_surface_owner();
        if constexpr (Async)
            if (self.scene_transition)
                throw std::logic_error("async Surface admission during trans is unsupported");
        if (lua_type(state, 2) != LUA_TSTRING) {
            self.write_direct_lua_log(state, 1, Async
                ? u8"bindSurfaceAsync\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059"
                : u8"bindSurface\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059");
            return 0;
        }
        const auto key = self.magic_paths.resolve(script_path_utf8(string_arg(state, 2),self.lua_context->declared_charset));
        if (!key) throw std::runtime_error("Surface resource alias is not registered");
        try {
            if constexpr (Async) (void)self.surface_cache().bind_async(*key);
            else (void)self.surface_cache().bind(*key);
        } catch (const SurfaceMissingError&) {
            // Failure is already recorded by the bounded Surface owner. No
            // cache image, lease or dummy worker request was published.
        }
        return 0;
    }
    static int unbind_surface(lua_State* state) {
        auto& self = engine(state);
        self.require_surface_owner();
        if (lua_type(state, 2) != LUA_TSTRING) {
            self.write_direct_lua_log(state, 1,
                u8"unbindSurface\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059"); return 0;
        }
        const auto key = self.magic_paths.resolve(script_path_utf8(string_arg(state, 2),self.lua_context->declared_charset));
        if (key && self.surfaces) (void)self.surfaces->unbind(*key);
        return 0;
    }
    static int restore_font_cache(lua_State* state) {
        auto& self = engine(state);
        self.require_font_owner();
        if (lua_type(state, 2) != LUA_TSTRING) {
            self.write_direct_lua_log(state, 1,
                u8"restoreFontCache\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059");
            return 0;
        }
        (void)self.restore_font(c_string_prefix(string_arg(state, 2)));
        return 0;
    }
    static int clear_surface_queue(lua_State* state) {
        auto& self = engine(state);
        self.require_surface_owner();
        if (lua_gettop(state) != 1) throw std::invalid_argument("clearSurfaceLoadQueue expects no arguments");
        if (self.surfaces) (void)self.surfaces->clear_pending();
        return 0;
    }
    static int loading_surface(lua_State* state) {
        auto& self = engine(state);
        self.require_surface_owner();
        bool loading = false;
        if (lua_type(state, 2) == LUA_TSTRING) {
            const auto key = self.magic_paths.resolve(script_path_utf8(string_arg(state, 2),self.lua_context->declared_charset));
            loading = key && self.surfaces && self.surfaces->is_loading(*key);
        } else loading = self.surfaces && self.surfaces->is_loading();
        lua_pushboolean(state, loading); return 1;
    }
    static int png_comment_result(lua_State* state) {
        const auto& comments = context(state).png_comment_frames.back().comments;
        lua_newtable(state);
        for (const auto& item : comments) {
            lua_pushlstring(state, item.first.data(), item.first.size());
            lua_pushlstring(state, item.second.data(), item.second.size());
            lua_rawset(state, -3);
        }
        return 1;
    }
    static int png_text(lua_State* state) {
        auto& self = engine(state);
        if (lua_type(state, 2) != LUA_TSTRING) {
            self.record("invalid_argument", "", "loadPngComments expects a resource path string");
            self.write_direct_lua_log(state, 1,
                u8"loadPngComments\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059");
            return empty_host_object(state);
        }
        self.read_resource(c_string_prefix(string_arg(state, 2)));
        if (!self.resource_bytes) {
            self.write_direct_lua_log(state, 1,
                u8"loadPngComments\u3067\u5bfe\u8c61\u306e\u30d5\u30a1\u30a4\u30eb\u304c\u898b\u3064\u304b\u308a\u307e\u305b\u3093");
            return empty_host_object(state);
        }
        const auto depth = self.png_comment_frames.size();
        if (depth == 32) throw std::length_error("PNG comment return depth exceeds 32");
        {
            PngCommentFrame frame{read_png_comments(*self.resource_bytes), 0};
            for (const auto& item : frame.comments) frame.bytes += item.first.size() + item.second.size();
            if (frame.bytes > 1024 * 1024 - self.png_comment_return_bytes)
                throw std::length_error("active PNG comment returns exceed 1 MiB payload");
            self.png_comment_frames.push_back(std::move(frame));
            self.png_comment_return_bytes += self.png_comment_frames.back().bytes;
        }
        lua_rawgeti(state, LUA_REGISTRYINDEX, self.png_comment_trampoline);
        const int status = lua_pcall(state, 0, 1, 0);
        self.png_comment_return_bytes -= self.png_comment_frames.back().bytes;
        self.png_comment_frames.resize(depth);
        if (status != 0) return lua_error(state);
        return 1;
    }
#include "runtime_emote.inc"
    static int magic_path(lua_State* state) {
        auto& self = engine(state);
        if (lua_type(state, 2) != LUA_TTABLE) {
            self.record("invalid_argument", "", "setMagicPath expects a table");
            self.write_direct_lua_log(state, 1,
                u8"setMagicPath\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059"); return 0;
        }
        lua_rawgeti(state, 2, 1);
        if (lua_type(state, -1) != LUA_TSTRING)
            throw std::invalid_argument("setMagicPath requires a string at index 1");
        self.magic_name.assign(string_arg(state, -1));
        lua_pop(state, 1);
        lua_rawgeti(state, 2, 2);
        if (lua_type(state, -1) != LUA_TSTRING)
            throw std::invalid_argument("setMagicPath requires a string at index 2");
        self.magic_target.assign(string_arg(state, -1));
        lua_pop(state, 1);
        self.magic_paths.set(self.magic_name, self.magic_target);
        return 0;
    }
    std::size_t parse_tag(lua_State* state, int index, bool allow_unnamed_table = false) {
        if (command_frames.size() >= 32) throw std::length_error("command nesting exceeds 32");
        command_frames.emplace_back();
        auto& tag = command_frames.back();
        tag.string_charset=lua_context->declared_charset;
        detail::TagPayloadSize size;
        if (lua_type(state, index) == LUA_TSTRING) tag.name.assign(string_arg(state, index));
        else if (lua_type(state, index) == LUA_TTABLE) {
            // Find the name before validating parameters; keep raw numeric keys intact.
            bool found_name = false;
            bool nonstring_name = false;
            lua_pushnil(state);
            while (lua_next(state, index)) {
                if (lua_type(state, -2) == LUA_TNUMBER) {
                    const double key = lua_tonumber(state, -2);
                    // In the verified finite int32 domain, truncation to 1 is [1, 2).
                    if (key >= 1.0 && key < 2.0) {
                        if (lua_type(state, -1) == LUA_TSTRING) {
                            if (nonstring_name) throw std::invalid_argument("tag name requires a raw string value");
                            tag.name.assign(string_arg(state, -1));
                            found_name = true;
                        } else {
                            if (!allow_unnamed_table || found_name || nonstring_name)
                                throw std::invalid_argument("tag name requires a raw string value");
                            nonstring_name = true;
                        }
                    }
                }
                lua_pop(state, 1);
            }
            if (!found_name && !allow_unnamed_table)
                throw std::invalid_argument("tag table requires a numeric name key truncating to 1");
            lua_pushnil(state);
            while (lua_next(state, index)) {
                if (lua_type(state, -2) == LUA_TSTRING
                    && (lua_type(state, -1) == LUA_TSTRING || lua_type(state, -1) == LUA_TNUMBER)) {
                    // Ownership stays in Impl across Lua API calls that may longjmp.
                    magic_name.assign(string_arg(state, -2));
                    if (lua_type(state, -1) == LUA_TSTRING) scratch.assign(string_arg(state, -1));
                    else scratch = normalize_tag_number(lua_tonumber(state, -1));
                    // A raw Lua table visits each string key once. Keep
                    // admission incremental while its owned parameters grow.
                    const auto inserted = tag.parameters.emplace(magic_name, scratch);
                    if (found_name && tag.parameters.size() == 1) {
                        detail::validate_tag_header(tag);
                        size.bytes = tag.name.size() + tag.source.size();
                    }
                    if (tag.parameters.size() > detail::maximum_tag_parameters)
                        throw std::length_error("tag parameter count exceeds 128");
                    size.add(tag.name, inserted.first->first, inserted.first->second);
                    size.check_limit();
                } else if (!found_name) {
                    const auto key = lua_type(state, -2) == LUA_TNUMBER ? lua_tonumber(state, -2) : 0.0;
                    if (!(key >= 1.0 && key < 2.0))
                        throw std::invalid_argument("invalid field in unnamed tag table");
                }
                lua_pop(state, 1);
            }
            // Rev3294 converts a table without a string name to an empty command.
            // Direct Command returns before dispatch; queued commands retain their own admission rules.
            if (!found_name) return 0;
        } else throw std::invalid_argument("tag expects a string or table");
        if (tag.parameters.empty()) {
            detail::validate_tag_header(tag);
            size.bytes = tag.name.size() + tag.source.size();
        }
        return size.bytes;
    }
    void push_parameters(lua_State* state) {
        lua_newtable(state);
        for (const auto& field : command_frames.back().parameters) {
            lua_pushlstring(state, field.first.data(), field.first.size());
            lua_pushlstring(state, field.second.data(), field.second.size());
            lua_rawset(state, -3);
        }
    }
    static int filter_operation(lua_State* state) {
        auto& self = context(state);
        lua_rawgeti(state, LUA_REGISTRYINDEX, self.tag_filter);
        lua_pushlstring(state, self.command_frames.back().name.data(), self.command_frames.back().name.size());
        lua_gettable(state, -2);
        if (lua_type(state, -1) != LUA_TFUNCTION) { lua_pushinteger(state, 0); return 1; }
        lua_rawgeti(state, LUA_REGISTRYINDEX, self.engine_reference);
        self.push_parameters(state);
        lua_call(state, 2, 1);
        if (lua_type(state, -1) != LUA_TNUMBER)
            throw std::invalid_argument("tag filter must return a finite int32 number");
        lua_pushinteger(state, normalize_key_number(lua_tonumber(state, -1)));
        return 1;
    }
    AutomodeWaitContext automode_wait_context() const noexcept {
        return {script.time_wait() || script.sound_wait().has_value()
                    || script.text_wait() != ScriptTextWait::none,
                script.video_wait().has_value()};
    }
    void consume_mode_transition(ModeEventKind kind, bool previous, bool current) {
        class Dispatcher final : public key_events::EventDispatcher {
        public:
            Dispatcher(Impl& owner, bool deferred) : owner_(owner), deferred_(deferred) {}
            bool dispatch_event(const ScriptTag& block) override {
                if (deferred_) {
                    // Project scheduling: retain the complete configured block
                    // until next pixels/caret are published and trans retires.
                    owner_.deferred_layer_events.push_block(block);
                    return false;
                }
                return owner_.dispatch_mode_event(block);
            }
        private:
            Impl& owner_;
            bool deferred_;
        } dispatcher(*this, scene_transition.has_value()
            && (kind == ModeEventKind::command_skip || kind == ModeEventKind::control_skip
                || (kind == ModeEventKind::automode && previous && !current)));
        mode_events.consume(kind, previous, current, dispatcher);
    }
    void publish_command_skip(const SkipCommandState& next, const CommandSkipModeEffects& effects) {
        const bool previous = skip.command_skip;
        if (effects.status_value) {
            auto staged_variables = variables;
            staged_variables.set("s.status.commandskip", *effects.status_value);
            variables = std::move(staged_variables);
        }
        skip = next;
        consume_mode_transition(ModeEventKind::command_skip, previous, next.command_skip);
    }
    void publish_control_skip(bool enabled, bool write_unchanged = false) {
        const bool previous = skip.control_skip;
        if (previous == enabled && !write_unchanged) return;
        auto staged_variables = variables;
        staged_variables.set("s.status.controlskip", std::int32_t{enabled ? 1 : 0});
        variables = std::move(staged_variables);
        skip.control_skip = enabled;
        consume_mode_transition(ModeEventKind::control_skip, previous, enabled);
    }
    void consume_control_input() {
        const bool down = [this] {
            const ConfiguredRawKeyQuery raw = [this](std::int32_t key, KeyQuery query) {
                return effective_key(key, query);
            };
            return key_configuration.is_down(14, raw);
        }();
        if (!down) publish_control_skip(false);
        else if (skip.allow && !skip.control_skip) publish_control_skip(true);
    }
    bool configured_decide(std::int32_t role) const {
        const ConfiguredRawKeyQuery raw = [this](std::int32_t key, KeyQuery query) {
            return effective_key(key, query);
        };
        return key_configuration.is_decide(role, raw);
    }
    bool consume_command_skip_exit_input() {
        if (!skip.command_skip || !configured_decide(13)) return false;
        auto next = skip;
        const auto effects = set_command_skip_mode(next, false, false);
        publish_command_skip(next, effects);
        return true;
    }
    bool consume_avoid_input() {
        const auto& configuration = avoid.configuration();
        if (configuration.file.empty()) return false;
        if (avoid_active) {
            if (configured_decide(16)) {
                auto staged = variables;
                staged.set("s.status.avoid", std::int32_t{0});
                audio.set_output_muted(false);
                variables = std::move(staged);
                avoid_overlay.reset();
                avoid_active = false;
            }
            return true;
        }
        if (!configured_decide(15)) return false;
        if (configuration.windowbutton != 0)
            throw std::logic_error("operational avoid supports only windowbutton0");
        if (!screen_dimensions || scene_transition || hide_previous_status || project_message_hidden
            || debug_skip_target || deferred_layer_events.size()
            || (surfaces && surfaces->stats().pending_jobs))
            throw std::logic_error("avoid requires an explicit viewport and resident ordinary view");
        if (script.status() != 0 && script.status() != 1 && script.status() != 3 && script.status() != 4)
            throw std::logic_error("avoid requires an ordinary executing script state");
        auto image = layer_reader()(configuration.file);
        if (!image) {
            if (!native_command_returns())
                throw std::runtime_error("avoid image was not found in explicit mounts");
            write_host_log(1, "avoid image was not found; using blank cover");
            RgbaImage fallback;
            fallback.width = fallback.height = 1;
            fallback.pixels = {0, 0, 0, 255};
            image = seal_immutable_rgba(std::make_shared<const RgbaImage>(std::move(fallback)));
        }
        (void)ordinary_frame(layer_scene, static_cast<unsigned>(screen_dimensions->width),
                             static_cast<unsigned>(screen_dimensions->height), {0, 0, 0, 0},
                             {}, 0, 0, true, image);
        auto staged = variables;
        staged.set("s.status.avoid", std::int32_t{1});
        audio.set_output_muted(true);
        variables = std::move(staged);
        avoid_overlay = image;
        avoid_active = true;
        return true;
    }
    void stage_exec_menu(const ExecCommandRequest& request) {
        if (exec_menu_transition || hide_previous_status || backlog_previous_status || backlog_bound_root
            || scene_transition || script.dialog_active() || has_fullscreen_video() || avoid_active || debug_skip_target)
            throw std::logic_error("exec menu requires an ordinary resident view without another modal owner");
        if (!script.started()) throw std::logic_error("exec menu requires a started script");
        if (automode.active || skip.command_skip || skip.control_skip)
            throw std::logic_error("exec menu with active automatic/skip mode is outside the verified ordinary scope");
        if (script.sound_wait() || script.video_wait() || script.text_wait() == ScriptTextWait::clear
            || (script.text_wait() == ScriptTextWait::display && !text_layers.was_tween_finished()))
            throw std::logic_error("exec menu with mixed media or unfinished text wait is outside the verified ordinary scope");
        if (request.action == ExecAction::hide && !project_message_hide)
            throw std::logic_error("exec hide requires an explicit project message view provider");
        if (request.action == ExecAction::backlog && !screen_dimensions)
            throw std::logic_error("exec backlog requires an explicit logical Stage viewport");
        const auto transition = prepare_exec_menu_transition(request, script.status(),
            script_stepping ? script_now : host->milliseconds(), input_controller.settings().use_touch_hold);
        // Native +ba4 is the real wait timer, not menu-only metadata. Its
        // write replaces the old deadline without advancing the frame clock.
        script.wait_timer(transition.requested_at, 0, script_clock_recorded ? script_now : 0);
        exec_menu_transition = transition;
        exec_menu_requested_at = transition.requested_at;
        click_waiting = false;
        input_controller.set_use_touch_hold(false);
    }
    bool enter_requested_exec_menu() {
        if (!exec_menu_transition) return false;
        const auto action = exec_menu_transition->action;
        exec_menu_transition.reset();
        // Enter captures the then-live checkpoint status. Native Execute writes
        // previous-status again here; the command's old value is not restored.
        if (action == ExecAction::hide) { enter_project_hide(); return true; }
        return enter_backlog_menu();
    }
    bool poll_exec_menu_timer() {
        if (!exec_menu_transition || script.status() != 4) return false;
        // Native Execute starts its loop gate at0. Expired timer and completed
        // display release4 to0 without setting that gate, so this same frame
        // continues its actual script. Honor any then-live callback status.
        (void)poll_wait_reasons(script_now);
        // With no completed reason, zero/equal/future timer leaves status4
        // pending and ends this frame. Only an ordinary status1/3 checkpoint
        // later consumes the forced flag; status4 does not directly Enter.
        return script.status() == 4;
    }
    bool check_configured_menus() {
        if (exec_menu_transition) return enter_requested_exec_menu();
        const ConfiguredRawKeyQuery raw = [this](std::int32_t key, KeyQuery query) {
            return effective_key(key, query);
        };
        // A configured key is only claimed by an installed native consumer.
        // There is currently no native right-click menu provider.
        if (hide_allowed && project_message_hide && key_configuration.is_decide(3, raw)) {
            enter_project_hide();
            return true;
        }
        if (backlog_requested || (backlog.menu_allowed() && key_configuration.is_decide(5, raw))) {
            backlog_requested=false;
            return enter_backlog_menu();
        }
        return false;
    }
    void enter_project_hide() {
        if (!project_message_hide)
            throw std::runtime_error("configured hide input requires an explicit project message view provider");
        if (debug_skip_target || hide_previous_status)
            throw std::logic_error("hide view nesting or debug-skip entry is unsupported");
        if (!script.started() || (script.status() != 0 && script.status() != 1 && script.status() != 3 && script.status() != 4))
            throw std::logic_error("hide producer requires an owned ordinary script state");
        const auto previous = script.status();
        const auto previous_hold = input_controller.settings().use_touch_hold;
        const auto clock = script_clock_recorded ? std::optional<std::uint32_t>(script_now) : std::nullopt;
        auto activity = std::make_shared<HideTextActivity>();
        activity->receiver = primary_text_owner;
        activity->resident = RuntimeResidentAccess::make(ScriptResidentKind::hide, previous, clock, previous_hold);
        const bool alpha = !text_layers.tween_configuration(TextTweenConfiguration::hide).empty();
        auto drag = prepare_temporary_drag_disable();
        // One true effect call reports the selected receiver it actually changed.
        // Ready/provider prefixes remain real; this is never a replayed transition.
        const auto effect = activity->receiver->transition_alpha_effect(false);
        if (!runtime_owner || runtime_owner->impl_.get() != this || retired
            || primary_text_owner != activity->receiver || script.status() != previous || effect.restore
            || activity->receiver->actual_timeline().owner_page_generation(effect.owner)
                != std::optional<std::uint64_t>(effect.page_generation))
            throw std::logic_error("Hide alpha-effect lost its real Runtime/frame/receiver qualification");
        activity->message = effect.owner; activity->page_generation = effect.page_generation;
        for (const auto& root : message_roots)
            if (root.second == effect.owner && layer_scene.contains(root.first)) {
                if (activity->root) throw std::logic_error("Hide receiver has more than one current logical root");
                activity->root = root.first;
            }
        precheck_temporary_drag(drag);
        hide_uses_alpha = alpha;
        hide_previous_status = script.enter_hide();
        commit_temporary_drag_writes(drag);
        hide_drag_latches.swap(drag.latches);
        hide_text_activity = std::move(activity);
        RuntimeResidentAccess::attach(script, hide_text_activity->resident);
        click_waiting = false;
        hide_touch_hold = previous_hold;
        input_controller.set_use_touch_hold(false);
        consume_mode_transition(ModeEventKind::hide, false, true);
        project_message_hidden = true;
    }

    void restore_project_hide() {
        if (!hide_previous_status) throw std::logic_error("hide recovery has no owned previous status");
        if (!script.started() || script.status() != 5)
            throw std::logic_error("hide recovery requires its active owned view state");
        auto drag = prepare_temporary_drag_restore();
        // Native Show consumes the then-live selected receiver, not the old
        // Hide receiver retained solely for caller/archive qualification.
        (void)primary_text_owner->transition_alpha_effect(true);
        precheck_temporary_drag(drag);
        script.restore_hide(*hide_previous_status);
        hide_previous_status.reset();
        hide_text_activity.reset();
        commit_temporary_drag_restore(std::move(drag));
        click_waiting = script.status() == 1;
        // Native RewindStatus recomputes hold from the restored status and
        // current permission; a menu may have changed allow while inactive.
        sync_touch_hold_from_status();
        try {
            replay_deferred_layers();
            consume_mode_transition(ModeEventKind::hide, true, false);
        } catch (...) {
            // Published callback effects are not rolled back or retried.
            project_message_hidden = false;
            hide_uses_alpha = false;
            throw;
        }
        project_message_hidden = false;
        hide_uses_alpha = false;
    }
    void require_no_view_checkpoint() const {
        if (layer_property_owners->has_live_emote_payload())
            throw std::logic_error("checkpoint with a live E-mote Player requires unsupported model persistence");
        if (std::any_of(layer_tween_continuations.begin(), layer_tween_continuations.end(),
            [&](const auto& recovery) { return layer_timeline.can_continue(recovery.token); }))
            throw std::logic_error("checkpoint with an owned layer Queue recovery is unsupported");
        if (backlog_view || backlog_requested || exec_menu_transition)
            throw std::logic_error("checkpoint with an owned or requested backlog view is unsupported");
        if (has_fullscreen_video() || !video_layers.empty())
            throw std::logic_error("checkpoint with an owned video decoder is unsupported");
        if (script.dialog_active())
            throw std::logic_error("checkpoint with an active modal dialog is unsupported");
        if (avoid_active)
            throw std::logic_error("checkpoint with an active avoid view is unsupported");
        if (!glyph_configurations.empty() || !active_glyph.empty())
            throw std::logic_error("checkpoint with owned glyph configuration is unsupported");
        if (scene_transition)
            throw std::logic_error("owned Scene transition checkpoint is unsupported");
        if (hide_previous_status || project_message_hidden || !hide_drag_latches.empty() || deferred_layer_events.size())
            throw std::logic_error("owned hide/deferred continuation checkpoint is unsupported");
    }
    bool has_owned_layer_state() const {
        return layers.size() || current_layers.size() || !message_presentations.empty()
            || !layer_tween_targets.empty() || layer_tween_sequence || !anime.empty() || layer_shaders.size();
    }
    static constexpr std::size_t maximum_temporary_drag_cells = 2 * LayerTree::maximum_nodes;
    static constexpr std::size_t maximum_temporary_drag_edits = 4096;
    void require_temporary_drag_boundary() const {
        require_input_owner();
        if (editing_layer_state || restore_preparing || slot_reconstruction
            || native_layer_events.staged() || pending_layer_events.staged()
            || native_layer_events.mutation_active() || pending_layer_events.mutation_active())
            throw std::logic_error("temporary drag requires published idle property/event owners");
    }
    void check_temporary_drag_latches(const std::vector<TemporaryDragLatch>& latches) const {
        if (latches.size() > maximum_temporary_drag_cells)
            throw std::length_error("temporary drag cell count exceeds its bound");
        for (const auto& latch : latches) {
            if (!latch.holder || !latch.original_draggable || latch.holder->mutation_active())
                throw std::logic_error("temporary drag latch has no idle original true cell");
            for (const auto& binding : latch.bindings) if (binding.property.valid()) {
                const auto event = binding.property.event_state();
                if (!layer_property_owners->owns(binding.property) || !event
                    || !event->same_owner(*latch.holder))
                    throw std::logic_error("temporary drag retained property generation/cell changed");
            }
        }
    }
    void check_temporary_drag_peak(const TemporaryDragBatch& batch,
            std::size_t proposed_edits = 0, std::size_t proposed_latches = 0) const {
        constexpr auto maximum = LayerPropertyOwnerLimits{}.max_metadata_bytes;
        std::size_t bytes = 0;
        const auto charge = [&](std::size_t value) {
            if (value > maximum - bytes)
                throw std::length_error("temporary drag exceeds the shared owning metadata peak");
            bytes += value;
        };
        const auto capacity = [&](std::size_t count, std::size_t width) {
            if (count > (maximum - bytes) / width)
                throw std::length_error("temporary drag vector capacity exceeds its metadata bound");
            bytes += count * width;
        };
        if (retired_frame_event_edits.capacity() > maximum_temporary_drag_edits
            || retired_hide_drag_latches.capacity() > maximum_temporary_drag_cells
            || proposed_edits > maximum_temporary_drag_edits || proposed_latches > maximum_temporary_drag_cells)
            throw std::length_error("temporary drag retirement capacity exceeds its bound");
        charge(layer_property_owners->stats().total_metadata_bytes);
        charge(native_layer_events.metadata_bytes()); charge(pending_layer_events.metadata_bytes());
        charge(retired_event_publication_bytes);
        capacity(retired_frame_event_edits.capacity(),sizeof(LayerEventEdit));
        capacity(retired_layer_property_edits.capacity(),sizeof(LayerPropertyEdit));
        capacity(retired_layer_property_views.capacity(),sizeof(LayerPropertyView));
        capacity(retired_animation_edits.capacity(),sizeof(LayerAnimationEdit));
        capacity(displayed_animation_properties.capacity(),sizeof(LayerPropertyView));
        capacity(retired_event_publications.capacity(),sizeof(LayerEventRegistryEdit));
        capacity(hide_drag_latches.capacity(),sizeof(TemporaryDragLatch));
        capacity(retired_hide_drag_latches.capacity(),sizeof(TemporaryDragLatch));
        capacity(batch.writes.capacity(),sizeof(TemporaryDragWrite));
        capacity(batch.latches.capacity(),sizeof(TemporaryDragLatch));
        // reserve may temporarily retain both the old and replacement vector.
        if (proposed_edits > retired_frame_event_edits.capacity()) capacity(proposed_edits,sizeof(LayerEventEdit));
        if (proposed_latches > retired_hide_drag_latches.capacity()) capacity(proposed_latches,sizeof(TemporaryDragLatch));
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
                        throw std::length_error("temporary drag retained cells exceed their shared bound");
                    cells[cell_count++] = latch.holder.get();
                }
                for (const auto& binding : latch.bindings)
                    property_accounted[index] = property_accounted[index] || binding.property.valid();
            }
        };
        collect(hide_drag_latches); collect(retired_hide_drag_latches); collect(batch.latches);
        // A retained real property is still in the factory's weak owner registry,
        // even after node removal. Charge held-only non-property cells here once.
        for (std::size_t i = 0; i < cell_count; ++i)
            if (!property_accounted[i]) charge(cells[i]->payload_bytes());
    }
    void stage_temporary_drag_write(TemporaryDragBatch& batch,
            const std::shared_ptr<LayerEventHolder>& holder, bool value) {
        if (!holder || holder->mutation_active())
            throw std::logic_error("temporary drag needs its idle actual event property");
        auto next = *holder->read(); next.state.draggable = value;
        batch.writes.push_back({holder,holder->prepare(std::move(next))});
    }
    void prepare_temporary_drag_retirement(const TemporaryDragBatch& batch, bool restoring) {
        if (retired_frame_event_edits.size() > maximum_temporary_drag_edits
            || batch.writes.size() > maximum_temporary_drag_edits - retired_frame_event_edits.size())
            throw std::length_error("temporary drag edits exceed the serial retirement bound");
        std::size_t retired_count = retired_hide_drag_latches.size();
        if (restoring) {
            if (retired_count > maximum_temporary_drag_cells
                || hide_drag_latches.size() > maximum_temporary_drag_cells - retired_count)
                throw std::length_error("temporary drag cell retirement exceeds its bound");
            retired_count += hide_drag_latches.size();
        }
        check_temporary_drag_latches(hide_drag_latches);
        check_temporary_drag_latches(retired_hide_drag_latches);
        check_temporary_drag_latches(batch.latches);
        const auto edits = retired_frame_event_edits.size() + batch.writes.size();
        check_temporary_drag_peak(batch,edits,retired_count);
        retired_frame_event_edits.reserve(edits);
        if (restoring) retired_hide_drag_latches.reserve(retired_count);
        check_temporary_drag_peak(batch);
    }
    void precheck_temporary_drag(const TemporaryDragBatch& batch) const {
        if (batch.writes.empty() && batch.latches.empty()) return;
        require_temporary_drag_boundary();
        check_temporary_drag_latches(hide_drag_latches);
        check_temporary_drag_latches(batch.latches);
        check_temporary_drag_peak(batch);
        for (const auto& write : batch.writes)
            if (!write.holder || !write.holder->can_commit(write.edit))
                throw std::logic_error("temporary drag candidate became stale before publication");
    }
    void commit_temporary_drag_writes(TemporaryDragBatch& batch) noexcept {
        for (auto& write : batch.writes) {
            if (!write.holder->commit(std::move(write.edit))) std::terminate();
            retired_frame_event_edits.push_back(std::move(write.edit));
        }
    }
    TemporaryDragBatch prepare_temporary_drag_disable() {
        require_temporary_drag_boundary();
        if (!hide_drag_latches.empty())
            throw std::logic_error("temporary drag nesting has an existing cell owner");
        TemporaryDragBatch batch;
        const auto collect = [&](const LayerTreeEntry& entry, bool next) {
            const auto& events = next ? pending_layer_events : native_layer_events;
            const auto holder = events.holder(entry.id);
            if (!holder || !holder->read()->state.draggable) return;
            LayerPropertyView property;
            const auto bound = layer_property_banks.find(entry.id);
            if (bound != layer_property_banks.end()) {
                property = next ? bound->second.next_readonly() : bound->second.current();
                const auto event = property.valid() ? property.event_state() : nullptr;
                if (!property.valid() || !layer_property_owners->owns(property) || !event
                    || !event->same_owner(*holder))
                    throw std::logic_error("temporary drag property/event bank identity differs");
            }
            auto found = std::find_if(batch.latches.begin(),batch.latches.end(),
                [&](const auto& latch) { return latch.holder->same_owner(*holder); });
            if (found == batch.latches.end()) {
                if (batch.latches.size() >= maximum_temporary_drag_cells)
                    throw std::length_error("temporary drag cell count exceeds its bound");
                batch.latches.push_back({holder,holder->read()->state.draggable,{}});
                found = batch.latches.end() - 1;
            }
            found->bindings.push_back({entry.id,next,std::move(property)});
        };
        const auto visit = [&](const auto& self, SceneNodeId parent, std::size_t depth) -> void {
            if (depth > LayerTree::maximum_depth)
                throw std::length_error("temporary drag child traversal exceeds its bound");
            // The real wrapper root traverses its selected next child table.
            for (const auto& entry : layers.children(parent)) {
                if (entry.kind == LayerTreeKind::group) self(self,entry.id,depth + 1);
                else {
                    collect(entry,false);
                    if (buffered_layers()) collect(entry,true);
                }
            }
        };
        visit(visit,scene_root,0);
        for (const auto& latch : batch.latches) stage_temporary_drag_write(batch,latch.holder,false);
        prepare_temporary_drag_retirement(batch,false); precheck_temporary_drag(batch);
        return batch;
    }
    TemporaryDragBatch prepare_temporary_drag_restore() {
        TemporaryDragBatch batch;
        if (hide_drag_latches.empty()) return batch;
        require_temporary_drag_boundary();
        check_temporary_drag_latches(hide_drag_latches);
        for (const auto& latch : hide_drag_latches)
            stage_temporary_drag_write(batch,latch.holder,latch.original_draggable);
        prepare_temporary_drag_retirement(batch,true); precheck_temporary_drag(batch);
        return batch;
    }
    void commit_temporary_drag_restore(TemporaryDragBatch&& batch) noexcept {
        commit_temporary_drag_writes(batch);
        // Original held cells remain the authority after deletion/replacement.
        // False cells were never latched, changed or retained by temporary drag.
        for (auto& latch : hide_drag_latches) retired_hide_drag_latches.push_back(std::move(latch));
        hide_drag_latches.clear();
    }
    key_events::PumpResult consume_raw_keys() {
        class LiveInput final : public key_events::KeyEventInput {
        public:
            explicit LiveInput(Impl& owner) : owner_(owner) {}
            void require_owner() const override { owner_.require_input_owner(); }
            bool is_push(std::int32_t key) const override { return owner_.effective_key(key, KeyQuery::push); }
            bool is_decide(std::int32_t key) const override { return owner_.effective_key(key, KeyQuery::decide); }
        private:
            Impl& owner_;
        } input(*this);
        class Dispatcher final : public key_events::EventDispatcher {
        public:
            explicit Dispatcher(Impl& owner) : owner_(owner) {}
            bool dispatch_event(const ScriptTag& block) override { return owner_.dispatch_mode_event(block); }
        private:
            Impl& owner_;
        } dispatcher(*this);
        return key_events.pump(input, dispatcher);
    }
    void publish_automode(AutomodeCommandState next, const AutomodeCommandEffects& effects) {
        const bool previous = automode.active;
        const bool active = next.active;
        std::optional<VariableStore> staged_variables;
        if (effects.status_value) {
            staged_variables.emplace(variables);
            staged_variables->set("s.status.automode", *effects.status_value);
        }
        static_assert(std::is_nothrow_move_assignable_v<AutomodeCommandState>);
        if (staged_variables) variables = std::move(*staged_variables);
        automode = std::move(next);
        if (effects.disable_touch_hold_requested) input_controller.set_use_touch_hold(false);
        // Native off publication clears only an unflagged deadline, before the
        // owned out event observes state. Auto's clock is not a time reason.
        if (effects.clear_deadline) script.clear_unflagged_deadline();
        consume_mode_transition(ModeEventKind::automode, previous, active);
    }
    bool automode_exit_requested() const {
        return automode.active && configured_decide(automode.stop_by_click ? 10 : 11);
    }
    bool consume_automode_exit_input() {
        if (!automode_exit_requested()) return false;
        auto next = automode;
        const auto effects = set_automode_mode(next, false, false, automode_wait_context());
        publish_automode(std::move(next), effects);
        return true;
    }
    SharedImageReader layer_reader(EngineCharset charset=EngineCharset::utf8) {
        return [this,charset](std::string_view path) -> SurfaceCache::Image {
            const auto key = magic_paths.resolve(script_path_utf8(path,charset));
            if (!key) return {};
            return surface_cache().load_image(*key, layer_image_limits);
        };
    }
    LayerShaderTextureReader shader_texture_reader(const LayerTree& tree, const Scene& next,
                                                   EngineCharset charset, bool local_frame) {
        auto mounted = layer_reader(charset);
        if (!native_command_returns()) return mounted;
        const auto* current = !local_frame && buffered_layers() ? &layer_scene : nullptr;
        return [&tree, &next, current, mounted = std::move(mounted)](std::string_view key) -> SurfaceCache::Image {
            std::optional<LayerTreeEntry> child;
            try {
                child = tree.lookup(key);
            } catch (const std::invalid_argument&) {
                // The mounted-image extension also accepts resource paths and aliases.
                return mounted(key);
            }
            if (!child) return mounted(key);
            if (!next.contains(child->id)) return {};
            const auto& node = next.node(child->id);
            if (node.source_owner) return node.source_owner->sample().rgba;
            if (node.image) return node.image;
            if (const auto output = next.completed_surface_output(child->id))
                return output->source->sample().rgba;
            // GetChild resolves the next path. A plain Group can still own a
            // completed current intermediate while the next target is cold.
            if (current && child->kind == LayerTreeKind::group && node.intermediate.enabled
                && current->contains(child->id)
                && current->node_readonly(child->id).intermediate.raw_format == node.intermediate.raw_format) {
                if (const auto output = current->completed_surface_output(child->id))
                    return output->source->sample().rgba;
            }
            return {};
        };
    }
    OrdinaryMaskLoadResult layer_mask(std::string_view path, EngineCharset charset = EngineCharset::utf8,
                                      bool allow_group_extent = true) {
        const auto key = magic_paths.resolve(script_path_utf8(path,charset));
        if (!key) return {};
        auto result = surface_cache().load_mask(*key, layer_image_limits, layer_scene_policy.render, path);
        if (allow_group_extent && result.kind == OrdinaryMaskLoadKind::other_format)
            if (const auto image = surface_cache().load_image(*key, layer_image_limits)) {
                auto mask = std::make_shared<OrdinaryMaskImage>();
                mask->width = image->width;
                mask->height = image->height;
                mask->requested_resource = path.empty() ? *key : std::string(path);
                mask->resolved_resource = *key;
                mask->extent_only = true;
                validate_ordinary_mask_image(*mask, layer_scene_policy.render);
                result.mask = std::move(mask);
            }
        return result;
    }
    static void apply_layer_mask(Scene& scene, const LayerTreeEntry& layer,
                                 const OrdinaryMaskLoadResult& update) {
        if (update.kind == OrdinaryMaskLoadKind::other_format) {
            if (layer.kind == LayerTreeKind::wrapped)
                return; // Native ordinary leaf rejects it without replacing its mask.
            (void)scene.set_ordinary_mask(layer.id, update.mask);
            return;
        }
        if (layer.kind == LayerTreeKind::wrapped
            && scene.node(layer.id).kind == SceneNodeKind::group) {
            if (update.kind == OrdinaryMaskLoadKind::alpha8)
                throw std::logic_error("dynamic wrapped foreground mask is unsupported");
            return; // No admitted leaf surface/mask owner exists in this domain.
        }
        (void)scene.set_ordinary_mask(layer.id, update.mask);
    }
    bool buffered_layers() const noexcept {
        return reference_commands.profile == ReferenceCommandProfile::android_arm64_rev3294;
    }
    void check_homing_scene_budget(const Scene& view, const GlyphHomingState* holder) const {
        if (!holder) return;
        auto nodes = view.size();
        for (const auto& entry : holder->tree.entries)
            if (!view.contains(entry.id) && ++nodes > layer_scene_policy.max_nodes)
                throw std::length_error("root and retained glyph share the Scene node budget");
    }
    const LayerTree& visible_layer_tree() const noexcept { return buffered_layers() ? current_layers : layers; }
    bool native_layer_visible(SceneNodeId id, const Scene* view = nullptr) const {
        const auto& scene = view ? *view : layer_scene;
        if (!scene.contains(id)) return false;
        for (auto current = id; current != scene_root; current = scene.parent(current)) {
            const auto& node = scene.node_readonly(current);
            if (!node.properties.visible || !node.properties.transform_active) return false;
        }
        return true;
    }
    static std::optional<double> layer_call_alpha(const Scene& scene,
            const LayerInteractionStates& states, SceneNodeId id,
            bool display, bool own_alpha = true, double inherited = 1) {
        if (!scene.contains(id)) return {};
        const auto leaf = id;
        for (; id != scene_root; id = scene.parent(id)) {
            const auto& node = scene.node_readonly(id);
            if (!node.properties.visible || !node.properties.transform_active) return {};
            const auto state = states.find(id);
            if (state != states.end() && (state->second.transform.scale.x <= 0
                || state->second.transform.scale.y <= 0)) return {};
            if (display && (own_alpha || id != leaf))
                inherited *= node.properties.opacity * node.properties.tint.a;
        }
        if (display && inherited < 0x1p-23) return {};
        return inherited;
    }
    std::optional<double> glyph_parent_alpha(const Scene& scene,
            const LayerInteractionStates& states,
            bool display, bool unlayered_messages) const {
        if (!homing_glyph || !text_layers.owner_has_wait_icon(homing_glyph->destination)) return {};
        const auto snapshot = text_layers.snapshot();
        if (project_message_hidden && !hide_uses_alpha
            && homing_glyph->destination == text_layers.actual_timeline().message_owner(snapshot.text.selected))
            return {};
        for (const auto& root : message_roots) {
            if (root.second != homing_glyph->destination) continue;
            const auto alpha = layer_call_alpha(scene, states, root.first, display);
            if (alpha) return alpha;
        }
        if (!unlayered_messages) return {};
        for (const auto& message : snapshot.text.messages) {
            if (message.owner_id != homing_glyph->destination || snapshot.layered.at(message.id)) continue;
            const auto presentation = message_presentations.find(message.owner_id);
            if (presentation == message_presentations.end()) return 1;
            const auto& value = presentation->second;
            if (!value.properties.visible || value.transform.scale.x <= 0 || value.transform.scale.y <= 0) return {};
            const auto alpha = display ? value.properties.opacity * value.properties.tint.a : 1;
            if (display && alpha < 0x1p-23) return {};
            return alpha;
        }
        return {};
    }
    void display_layer_videos(const Scene& scene,
            const LayerInteractionStates& states,
            bool unlayered_messages = true) const {
        if (!video || video_layers.empty()) return;
        const auto clock = script_clock_recorded ? std::uint64_t(script_now) : host->milliseconds();
        if (clock > UINT32_MAX) throw std::out_of_range("video display requires a nonwrapping uint32 owner clock");
        for (const auto& item : video_layers)
            if (layer_call_alpha(scene, states, item.first, true, false))
                video->display(item.second, static_cast<std::uint32_t>(clock));
        const auto parent = glyph_parent_alpha(scene, states, true, unlayered_messages);
        if (parent) for (const auto& item : video_layers)
            if (layer_call_alpha(homing_glyph->scene, homing_glyph->states,
                                 item.first, true, false, *parent))
                video->display(item.second, static_cast<std::uint32_t>(clock));
        // Completion stays queued for the ordinary owner pump. No script,
        // listener or wait restoration runs while preparing a display frame.
    }
    bool native_layer_hit(SceneNodeId id, const SceneNode* candidate = nullptr,
                          const LayerInteraction* candidate_interaction = nullptr,
                          const Scene* view = nullptr,
                          const LayerInteractionStates* states = nullptr,
                          bool local_frame = false) const {
        const auto& scene = view ? *view : layer_scene;
        auto node = candidate ? *candidate : scene.node(id);
        if (!local_frame && has_bound_animation(id)) {
            const bool pending=states==&pending_layer_interactions || view==&pending_layer_scene;
            const auto selected=selected_animation_state(id,pending)->selected_frame();
            if (!selected || !selected->owner) throw std::logic_error("Animation hit has no actual retained frame");
            const auto inner=selected->owner->property(false).snapshot().node;
            if (!inner.properties.visible) return false;
            auto properties = node.properties;
            node = inner;
            node.properties.transform = compose_affine(properties.transform, inner.properties.transform);
            node.properties.clip = properties.clip;
        }
        if (node.kind == SceneNodeKind::group) return false;
        const auto& interaction = candidate_interaction ? *candidate_interaction
            : (states ? *states : layer_interactions).at(id);
        if (node.properties.clip) throw std::logic_error("native layer frame-clip hit is outside the supported scope");
        for (auto parent = scene.parent(id); parent != scene_root; parent = scene.parent(parent))
            if (scene.node(parent).properties.clip)
                throw std::logic_error("native ancestor-clip hit is outside the supported scope");
        const auto inverse = node.matrix_cache ? node.matrix_cache->read().inverse : Affine2D{};
        const auto logical=node.requested_source_rectangle ? node.logical_bounds() : node.bounds;
        const auto requested=node.requested_source_rectangle ? node.requested_source_rectangle : node.source_rectangle;
        const LayerHitGeometry geometry{inverse, logical.width, logical.height,
            requested ? Point{requested->x,requested->y}
                : node.source ? Point{double(node.source->x),double(node.source->y)} : Point{}};
        const auto raw = pointer_input().raw_mouse;
        std::shared_ptr<const RgbaImage> hit_source=node.image;
        if (node.source_owner) hit_source=node.source_owner->sample().rgba;
        const auto result = node.kind == SceneNodeKind::image
            ? test_layer_hit(raw, geometry, hit_source.get(), interaction.threshold)
            : test_filled_layer_hit(raw, geometry,
                {interaction.surface_width, interaction.surface_height, interaction.filled_alpha}, interaction.threshold);
        switch (result.status) {
        case LayerHitStatus::hit: return true;
        case LayerHitStatus::no_surface:
        case LayerHitStatus::outside_layer:
        case LayerHitStatus::outside_surface:
        case LayerHitStatus::below_threshold: return false;
        default: throw std::logic_error("native hit surface or geometry is outside the supported scope");
        }
    }
    bool layer_listener_dispatches_now() const noexcept {
        const auto status = static_cast<std::uint32_t>(script.status());
        // The owned input0 transition uses status4 but still owns the caret.
        return !script.scene_transition_active() && (status == 0 || status == 1 || status == 3 || status == 4);
    }
    void deliver_owned_layer_event(const ScriptTag& block) {
        if (layer_events_suppressed) return;
        if (layer_listener_dispatches_now()) dispatch_mode_event(block);
        else deferred_layer_events.push_block(block);
    }
    struct GenericUiCallbackScope {
        Impl& owner;
        std::size_t depth;
        explicit GenericUiCallbackScope(Impl& value) : owner(value), depth(value.callback_frames.size()) {
            if (depth >= 32) throw std::length_error("generic UI callback nesting exceeds 32");
            owner.callback_frames.push_back({-1, {}, {}});
        }
        ~GenericUiCallbackScope() { owner.callback_frames.resize(depth); }
    };
    bool in_layer_stage = false;
    std::optional<std::size_t> stage_handler_floor;
    struct LayerStagePauseScope {
        Impl& owner;
        bool saved_stage;
        explicit LayerStagePauseScope(Impl& value) : owner(value), saved_stage(value.in_layer_stage) {
            owner.in_layer_stage = false;
        }
        ~LayerStagePauseScope() { owner.in_layer_stage = saved_stage; }
    };
    void deliver_generic_ui_callback(const OwnedEventCallback& callback) {
        if (layer_events_suppressed || !callback) return;
        if (const auto& recipe = callback.recipe()) {
            if (recipe->kind == CallbackRecipeKind::tag) {
                deliver_owned_layer_event(recipe->tag);
                return;
            }
            LayerStagePauseScope pause_stage(*this);
            const auto depth = callback_frames.size();
            if (depth >= 32) throw std::length_error("generic UI callback nesting exceeds 32");
            const int base = lua_gettop(lua);
            validate_handler_path(recipe->name);
            callback_frames.push_back({-1, recipe->name, {}});
            try {
                lua_rawgeti(lua, LUA_REGISTRYINDEX, handler_trampoline);
                const int status = lua_pcall(lua, 0, 0, 0);
                if (status != 0)
                    scratch.assign(lua_type(lua, -1) == LUA_TSTRING ? string_arg(lua, -1) : "non-string generic UI callback error");
                lua_settop(lua, base); callback_frames.resize(depth);
                if (status != 0) throw std::runtime_error(scratch);
            } catch (...) {
                lua_settop(lua, base); callback_frames.resize(depth); throw;
            }
            return;
        }
        // Opaque Lua targets must themselves enter the existing protected call;
        // this lease protects C++ captures through replacement and exceptions.
        LayerStagePauseScope pause_stage(*this);
        GenericUiCallbackScope scope(*this);
        (void)callback.invoke();
    }
    void emit_native_layer_event(SceneNodeId id, LayerEventType type) {
        const auto listener = native_layer_events.copy_enabled_listener(id, type);
        if (!listener || !admit_layer_listener(layer_once, type, listener->penetration, layer_events_suppressed)) return;
        if (listener->callback) deliver_generic_ui_callback(listener->callback);
        else deliver_owned_layer_event(listener->tag);
    }
    void begin_native_drag(SceneNodeId id) {
        const auto state = native_layer_events.state(id);
        if (!state || !state->draggable) return;
        emit_native_layer_event(id, LayerEventType::dragin);
        // BeginDrag samples after its listener; deletion cannot attach to a replacement.
        if (!native_layer_events.contains(id) || !layer_scene.contains(id)) return;
        const auto pointer = pointer_input().mouse;
        const Point rounded{static_cast<float>(pointer.x), static_cast<float>(pointer.y)};
        if (!std::isfinite(rounded.x) || !std::isfinite(rounded.y))
            throw std::out_of_range("drag pointer exceeds the finite float-coordinate scope");
        native_layer_events.record_drag_origin(id, rounded,
            layer_interactions.at(id).transform.position);
    }
    void move_native_drag(SceneNodeId id, const LayerEventNodeState& state) {
        const auto pointer = pointer_input().mouse;
        auto& interaction = layer_interactions.at(id);
        const auto& area = interaction.drag_area;
        float x = static_cast<float>(pointer.x) - static_cast<float>(state.drag_start.x)
            + static_cast<float>(state.layer_start.x);
        float y = static_cast<float>(pointer.y) - static_cast<float>(state.drag_start.y)
            + static_cast<float>(state.layer_start.y);
        if (!std::all_of(area.begin(), area.end(), [](float value) { return value == 0; })) {
            x = std::clamp(x, area[0], area[2]); y = std::clamp(y, area[1], area[3]);
        }
        if (!std::isfinite(x) || !std::isfinite(y) || std::abs(x) > 1e6 || std::abs(y) > 1e6)
            throw std::out_of_range("drag position exceeds the bounded layer-coordinate scope");
        auto node = layer_scene.node(id);
        auto next_interaction = interaction;
        next_interaction.transform.position = {x,y};
        assign_layer_transform(node,next_interaction.transform);
        std::vector<LayerPropertyWrite> property_writes;
        const auto binding = layer_property_banks.find(id);
        if (binding != layer_property_banks.end())
            append_ordinary_property_write(property_writes, binding->second.current(), node,
                next_interaction, native_layer_events, id);
        auto property_publication = prepare_ordinary_property_publication(std::move(property_writes));
        precheck_ordinary_property_publication(property_publication);
        const bool share_pending = buffered_layers() && !forked_layer_states.count(id)
            && pending_layer_scene.contains(id)
            && (binding == layer_property_banks.end()
                || binding->second.current().same_owner(binding->second.next_readonly()));
        if (share_pending) {
            auto pending_node = pending_layer_scene.node(id);
            auto pending_interaction = pending_layer_interactions.at(id);
            pending_interaction.transform.position = {x,y};
            assign_layer_transform(pending_node, pending_interaction.transform);
            pending_layer_scene.update(id, std::move(pending_node));
            pending_layer_interactions.at(id) = std::move(pending_interaction);
        }
        layer_scene.update(id, std::move(node));
        interaction = std::move(next_interaction);
        commit_ordinary_property_publication(std::move(property_publication));
    }
    struct TextLinkStageOwner {
        TextOwnerId owner = 0;
        std::optional<SceneNodeId> root;
        std::string message;
        std::vector<TextLinkId> links;
    };
    struct TextLinkStageCohort {
        std::vector<SceneNodeId> order;
        std::map<SceneNodeId, TextLinkStageOwner> layered;
        std::vector<TextLinkStageOwner> unlayered;
    };
    TextLinkStageCohort capture_text_link_stage() const {
        TextLinkStageCohort result;
        std::vector<SceneNodeId> pending = layer_scene.children();
        result.order.reserve(layer_scene.size());
        while (!pending.empty()) {
            const auto id = pending.back(); pending.pop_back(); result.order.push_back(id);
            const auto children = layer_scene.children(id);
            pending.insert(pending.end(), children.begin(), children.end());
        }
        std::set<TextOwnerId> captured;
        const auto capture = [&](TextOwnerId owner, std::optional<SceneNodeId> root, std::string message) {
            return TextLinkStageOwner{owner, root, std::move(message), text_layers.owner_link_identities(owner)};
        };
        for (const auto id : result.order) {
            const auto found = message_roots.find(id);
            if (found == message_roots.end() || !text_layers.actual_timeline().contains_owner(found->second)
                || !captured.insert(found->second).second) continue;
            auto item = capture(found->second, id, {});
            if (!item.links.empty()) result.layered.emplace(id, std::move(item));
        }
        for (const auto& message : text_layers.message_identities()) {
            if (message.layered || !captured.insert(message.owner).second) continue;
            auto item = capture(message.owner, {}, message.id);
            if (!item.links.empty()) result.unlayered.push_back(std::move(item));
        }
        return result;
    }
    static bool native_text_character_hit(const TextCharacterGeometry& character,
            const Affine2D& parent, const std::optional<PixelRect>& parent_clip, RawLayerPoint raw) {
        if (!character.visible) return false;
        const auto& quad = character.hit_quad;
        const auto clip = parent_clip && quad.clip
            ? std::optional<PixelRect>(intersect_pixels(*parent_clip, *quad.clip))
            : parent_clip ? parent_clip : quad.clip;
        if (clip) {
            const double x = static_cast<float>(raw.x) + 0.5f;
            const double y = static_cast<float>(raw.y) + 0.5f;
            if (x < clip->x || y < clip->y || x >= double(clip->x) + clip->width
                || y >= double(clip->y) + clip->height) return false;
        }
        if (quad.bounds.width <= 0 || quad.bounds.height <= 0) return false;
        const Affine2D origin{1, 0, 0, 1, quad.bounds.x, quad.bounds.y};
        const auto inverse = inverse_layer_hit_transform(
            compose_affine(parent, compose_affine(quad.transform, origin)));
        if (!inverse) throw std::logic_error("text Link hit requires a finite invertible character transform");
        const LayerHitGeometry geometry{*inverse, quad.bounds.width, quad.bounds.height,
            quad.source ? Point{double(quad.source->x), double(quad.source->y)} : Point{}};
        LayerHitResult hit;
        if (quad.image) hit = test_layer_hit(raw, geometry, quad.image.get(), character.hit_threshold);
        else {
            // Ordinary square UI is a native-sized white filled Surface.
            // Its source alpha is independent of birth/tween/pulse/display alpha.
            if (!std::isfinite(quad.bounds.width) || !std::isfinite(quad.bounds.height)
                || quad.bounds.width > 8192 || quad.bounds.height > 8192
                || std::floor(quad.bounds.width) != quad.bounds.width
                || std::floor(quad.bounds.height) != quad.bounds.height)
                throw std::logic_error("text Link filled hit exceeds the ordinary integer Surface scope");
            hit = test_filled_layer_hit(raw, geometry,
                {static_cast<unsigned>(quad.bounds.width), static_cast<unsigned>(quad.bounds.height), std::uint8_t{255}},
                character.hit_threshold);
        }
        switch (hit.status) {
        case LayerHitStatus::hit: return true;
        case LayerHitStatus::no_surface:
        case LayerHitStatus::outside_layer:
        case LayerHitStatus::outside_surface:
        case LayerHitStatus::below_threshold: return false;
        default: throw std::logic_error("text Link hit surface or geometry is outside the supported scope");
        }
    }
    void consume_text_link_stage(const TextLinkStageOwner& captured) {
        if (!text_layers.actual_timeline().contains_owner(captured.owner)) return;
        Affine2D parent;
        std::optional<PixelRect> clip;
        if ((project_message_hidden && !hide_uses_alpha
                && captured.owner == text_layers.actual_timeline().message_owner(
                    text_layers.actual_timeline().selected_message()))
            || (backlog_previous_status && backlog_view && captured.owner == backlog_menu_owner)) return;
        if (captured.root) {
            const auto root = message_roots.find(*captured.root);
            if (!layer_scene.contains(*captured.root) || root == message_roots.end()
                || root->second != captured.owner
                || !layer_call_alpha(layer_scene, layer_interactions, *captured.root, false)) return;
            for (auto id = *captured.root; id != scene_root; id = layer_scene.parent(id)) {
                const auto node = layer_scene.node(id);
                parent = compose_affine(node.properties.transform, parent);
                if (node.properties.clip) clip = clip
                    ? std::optional<PixelRect>(intersect_pixels(*clip, *node.properties.clip)) : node.properties.clip;
            }
        } else {
            if (!text_layers.message_is_current(captured.message, captured.owner, false)) return;
            const auto presentation = message_presentations.find(captured.owner);
            if (presentation != message_presentations.end()) {
                const auto& value = presentation->second;
                if (!value.properties.visible || value.transform.scale.x <= 0 || value.transform.scale.y <= 0) return;
                parent = value.properties.transform; clip = value.properties.clip;
            }
        }
        const auto links = text_layers.owner_link_characters(captured.owner);
        const auto characters = text_layers.owner_character_geometry(captured.owner);
        std::map<std::uint32_t, const TextCharacterGeometry*> geometry;
        for (const auto& character : characters) geometry.emplace(character.id, &character);
        const auto raw = pointer_input().raw_mouse;
        const bool activate = effective_key(1, KeyQuery::decide);
        std::vector<TextLinkInput> input;
        for (const auto& link : links) {
            if (std::find(captured.links.begin(), captured.links.end(), link.id) == captured.links.end()) continue;
            bool inside = false;
            if (link.enabled) for (const auto id : link.characters) {
                const auto character = geometry.find(id);
                if (character != geometry.end() && native_text_character_hit(*character->second, parent, clip, raw)) {
                    inside = true; break;
                }
            }
            input.push_back({link.id, inside, inside && activate});
        }
        // Publish click-disable and emphasis before exposing the owning block.
        // An exception in its callback never rewinds or re-fires the old click.
        const auto events = text_layers.consume_link_input(captured.owner, input);
        for (const auto& event : events) {
            if (captured.root) {
                const auto current=message_roots.find(*captured.root);
                if (!layer_scene.contains(*captured.root) || current==message_roots.end()
                    || current->second!=captured.owner) break;
            } else if (!text_layers.message_is_current(captured.message,captured.owner,false)) break;
            if (event.callback) deliver_generic_ui_callback(event.callback);
            else if (event.type == TextLinkEventType::click) deliver_owned_layer_event(event.event);
        }
    }

    std::vector<LayerEventEdit> retired_frame_event_edits;

    void publish_frame_event_state(const LayerPropertyView& property, LayerEventNodeState state) {
        const auto holder = property.event_state();
        if (!holder || !layer_property_owners->owns(property))
            throw std::logic_error("frame event receiver is outside the actual property generation");
        auto value = *holder->read();
        value.state = state;
        auto edit = holder->prepare(std::move(value));
        constexpr std::size_t maximum = 4096;
        if (retired_frame_event_edits.size() >= maximum)
            throw std::length_error("frame event retirement exceeds its serial execution bound");
        retired_frame_event_edits.reserve(retired_frame_event_edits.size() + 1);
        const auto metadata = layer_property_owners->stats().total_metadata_bytes;
        const auto wrappers = retired_frame_event_edits.capacity() * sizeof(LayerEventEdit)
            + retired_layer_property_edits.capacity() * sizeof(LayerPropertyEdit)
            + retired_layer_property_views.capacity() * sizeof(LayerPropertyView)
            + retired_animation_edits.capacity() * sizeof(LayerAnimationEdit)
            + displayed_animation_properties.capacity() * sizeof(LayerPropertyView)
            + retired_event_publications.capacity() * sizeof(LayerEventRegistryEdit);
        if (retired_frame_event_edits.capacity() > maximum
            || metadata > LayerPropertyOwnerLimits{}.max_metadata_bytes
            || wrappers > LayerPropertyOwnerLimits{}.max_metadata_bytes - metadata)
            throw std::length_error("frame event publication exceeds the shared owning metadata peak");
        if (!holder->can_commit(edit)) throw std::logic_error("frame event publication became stale");
        if (!holder->commit(std::move(edit))) std::terminate();
        retired_frame_event_edits.push_back(std::move(edit));
    }
    void emit_frame_event(const LayerPropertyView& property, LayerEventType type) {
        const auto holder = property.event_state();
        const auto value = holder->read();
        const auto slot = unsigned(type);
        const auto listener = value->state.enabled.at(slot) ? value->callbacks.at(slot) : nullptr;
        if (!listener || !admit_layer_listener(layer_once, type, listener->penetration, layer_events_suppressed)) return;
        // This lease is the actual stored target; ordinary dispatch does not
        // invoke its copy constructor and replacement cannot destroy it mid-call.
        if (listener->callback) deliver_generic_ui_callback(listener->callback);
        else deliver_owned_layer_event(listener->tag);
    }
    bool frame_property_hit(const LayerPropertyView& property, const LayerLeafInteraction& interaction,
            Affine2D /*forward*/) const {
        const auto value = property.snapshot();
        const auto& node = value.node;
        if (node.properties.clip)
            throw std::logic_error("native frame clip hit is outside the supported scope");
        const auto inverse = node.matrix_cache ? node.matrix_cache->read().inverse : Affine2D{};
        const auto logical = node.requested_source_rectangle ? node.logical_bounds() : node.bounds;
        const auto requested = node.requested_source_rectangle ? node.requested_source_rectangle : node.source_rectangle;
        const LayerHitGeometry geometry{inverse, logical.width, logical.height,
            requested ? Point{requested->x, requested->y}
                : node.source ? Point{double(node.source->x), double(node.source->y)} : Point{}};
        auto source = node.image;
        if (node.source_owner) source = node.source_owner->sample().rgba;
        const auto raw = pointer_input().raw_mouse;
        const auto result = node.kind == SceneNodeKind::image
            ? test_layer_hit(raw, geometry, source.get(), interaction.threshold)
            : test_filled_layer_hit(raw, geometry,
                {interaction.surface_width, interaction.surface_height, interaction.filled_alpha}, interaction.threshold);
        switch (result.status) {
        case LayerHitStatus::hit: return true;
        case LayerHitStatus::no_surface:
        case LayerHitStatus::outside_layer:
        case LayerHitStatus::outside_surface:
        case LayerHitStatus::below_threshold: return false;
        default: throw std::logic_error("frame hit source or geometry is outside the supported scope");
        }
    }
    void move_frame_drag(const LayerPropertyView& property, const LayerLeafInteraction& interaction,
            const LayerEventNodeState& state) {
        const auto pointer = pointer_input().mouse;
        const auto& area = interaction.drag_area;
        float x = static_cast<float>(pointer.x) - static_cast<float>(state.drag_start.x)
            + static_cast<float>(state.layer_start.x);
        float y = static_cast<float>(pointer.y) - static_cast<float>(state.drag_start.y)
            + static_cast<float>(state.layer_start.y);
        if (!std::all_of(area.begin(), area.end(), [](float value) { return value == 0; })) {
            x = std::clamp(x, area[0], area[2]); y = std::clamp(y, area[1], area[3]);
        }
        if (!std::isfinite(x) || !std::isfinite(y) || std::abs(x) > 1e6 || std::abs(y) > 1e6)
            throw std::out_of_range("frame drag position exceeds the bounded layer-coordinate scope");
        auto value = property.snapshot();
        value.transform.position = {x, y};
        assign_layer_transform(value.node, value.transform);
        auto publication = prepare_ordinary_property_publication({{property, std::move(value)}});
        precheck_ordinary_property_publication(publication);
        commit_ordinary_property_publication(std::move(publication));
    }
    void consume_frame_leaf(const LayerPropertyView& property, const LayerLeafInteraction& interaction,
            Affine2D forward, float) {
        if (!layer_property_owners->owns(property))
            throw std::logic_error("frame Execute used a retired actual property");
        const auto holder = property.event_state();
        const auto initial = holder->read();
        bool active = initial->state.draggable;
        for (unsigned slot = 0; slot < 3; ++slot)
            active = active || (initial->state.enabled[slot] && initial->state.callback_present[slot]);
        if (!active) return;
        const bool hit = frame_property_hit(property, interaction, forward);
        const bool previous_hit = initial->state.previous_hit;
        if (hit && !initial->state.draggable && effective_key(1, KeyQuery::decide))
            emit_frame_event(property, LayerEventType::click);
        if (retired) return;
        if (hit && !previous_hit) emit_frame_event(property, LayerEventType::rollover);
        if (retired) return;
        if (!hit && previous_hit) emit_frame_event(property, LayerEventType::rollout);
        if (retired) return;
        auto state = holder->read()->state;
        if (state.draggable) {
            const bool dragging = state.drag_start.x != -1 || state.drag_start.y != -1;
            if (!dragging) {
                if (hit && effective_key(1, KeyQuery::down_edge)) {
                    revoke_touch_release();
                    emit_frame_event(property, LayerEventType::dragin);
                    if (retired) return;
                    const auto pointer = pointer_input().mouse;
                    const Point rounded{static_cast<float>(pointer.x), static_cast<float>(pointer.y)};
                    if (!std::isfinite(rounded.x) || !std::isfinite(rounded.y))
                        throw std::out_of_range("frame drag pointer exceeds the finite float-coordinate scope");
                    state = holder->read()->state;
                    state.drag_start = rounded;
                    state.layer_start = property.transform().position;
                    publish_frame_event_state(property, state);
                }
            } else {
                if (!invalid_drag_sample()) move_frame_drag(property, interaction, state);
                if (effective_key(1, KeyQuery::down)) emit_frame_event(property, LayerEventType::drag);
                else {
                    emit_frame_event(property, LayerEventType::dragout);
                    if (retired) return;
                    state = holder->read()->state;
                    state.drag_start = {-1, -1};
                    publish_frame_event_state(property, state);
                }
            }
        }
        if (retired) return;
        state = holder->read()->state;
        state.previous_hit = hit;
        publish_frame_event_state(property, state);
    }
    void consume_animation_frame_stage(SceneNodeId id) {
        if (!has_bound_animation(id) || !layer_call_alpha(layer_scene, layer_interactions, id, false)) return;
        const auto property = ordinary_property_view(id, false);
        const auto selection = property.animation_state()->read();
        LayerChildExecutionContext context;
        context.common_now = script_now;
        const auto outer=layer_scene.node(id);
        context.incoming = outer.matrix_cache ? outer.matrix_cache->read().forward : Affine2D{};
        context.alpha = static_cast<float>(layer_scene.node(id).properties.opacity);
        if (layer_scene.node(id).properties.clip)
            throw std::logic_error("Animation frame Execute under a frame clip is unsupported");
        for (auto parent = layer_scene.parent(id); parent != scene_root; parent = layer_scene.parent(parent)) {
            const auto ancestor = layer_scene.node(parent);
            if (ancestor.properties.clip)
                throw std::logic_error("Animation frame Execute under an ancestor clip is unsupported");
            context.alpha *= static_cast<float>(ancestor.properties.opacity);
        }
        context.consume_leaf = [this](const auto& receiver, const auto& interaction, Affine2D forward, float alpha) {
            consume_frame_leaf(receiver, interaction, forward, alpha);
        };
        execute_layer_animation_frame(*selection, context);
    }

    void update_native_layer_matrix(SceneNodeId id) {
        if (!layer_scene.contains(id)) return;
        const auto node=layer_scene.node(id);
        if (!node.properties.transform_active || !node.matrix_cache) return;
        for (auto parent=layer_scene.parent(id); parent!=scene_root; parent=layer_scene.parent(parent)) {
            const auto ancestor=layer_scene.node(parent);
            if (!ancestor.properties.visible || !ancestor.properties.transform_active) return;
        }
        Affine2D incoming;
        const auto parent=layer_scene.parent(id);
        if (parent!=scene_root) {
            const auto owner=layer_scene.node(parent).matrix_cache;
            if (owner) incoming=owner->read().forward;
        }
        node.matrix_cache->update(compose_affine(incoming,node.properties.transform));
    }
    void consume_native_layer_stage(const TextLinkStageCohort& text_cohort) {
        // Fixed Scene/text identities; every owner is reacquired after prior listeners.
        const auto& order = text_cohort.order;
        for (const auto id : order) {
            update_native_layer_matrix(id);
            consume_backlog_stage(id);
            consume_slider_stage(id);
            const auto text = text_cohort.layered.find(id);
            if (text != text_cohort.layered.end()) consume_text_link_stage(text->second);
            consume_animation_frame_stage(id);
            if (retired) return;
            if (!native_layer_visible(id) || !native_layer_events.producer_active(id)) continue;
            const auto node = layer_scene.node(id);
            if (node.kind == SceneNodeKind::group) continue;
            const bool hit = native_layer_hit(id);
            auto state = native_layer_events.state(id);
            if (!state) continue;
            const bool previous_hit = state->previous_hit;
            constexpr auto out = static_cast<unsigned>(LayerEventType::rollout);
            if (rebuild_options.pc_touch_compat && hit && input_controller.plain_tap()
                && key_input.query(138, KeyQuery::decide) && !state->draggable
                && state->enabled[out] && state->callback_present[out]) {
                const auto holder = native_layer_events.holder(id);
                touch_release.targets.insert_or_assign(id, TouchRelease::Target{holder,holder->read()->callbacks[out]});
            }
            if (hit && !state->draggable && effective_key(1, KeyQuery::decide))
                emit_native_layer_event(id, LayerEventType::click);
            if (hit && !previous_hit) emit_native_layer_event(id, LayerEventType::rollover);
            if (!hit && previous_hit) emit_native_layer_event(id, LayerEventType::rollout);
            state = native_layer_events.state(id);
            if (state && state->draggable && layer_scene.contains(id)) {
                const bool dragging = state->drag_start.x != -1 || state->drag_start.y != -1;
                if (!dragging) {
                    if (hit && effective_key(1, KeyQuery::down_edge)) {
                        revoke_touch_release();
                        begin_native_drag(id);
                    }
                } else {
                    if (!invalid_drag_sample()) move_native_drag(id, *state);
                    if (effective_key(1, KeyQuery::down)) emit_native_layer_event(id, LayerEventType::drag);
                    else {
                        emit_native_layer_event(id, LayerEventType::dragout);
                        if (native_layer_events.contains(id)) native_layer_events.clear_drag_origin(id);
                    }
                }
            }
            native_layer_events.set_previous_hit(id, hit);
        }
    }
    static constexpr std::size_t event_publication_budget = 16 * 1024 * 1024;
    std::size_t remaining_event_publication_budget() const noexcept {
        return event_publication_budget - std::min(event_publication_budget, retired_event_publication_bytes);
    }
    struct EventPublication {
        std::optional<LayerEventRegistryEdit> token;
    };
    EventPublication prepare_event_publication(std::initializer_list<LayerEventRegistry*> candidates,
                                                 bool serial_rosters = false) {
        std::vector<LayerEventRegistry*> staged;
        staged.reserve(candidates.size());
        for (auto* registry : candidates)
            if (registry && registry->staged()) staged.push_back(registry);
        if (staged.empty()) return {};
        if (retired_event_publications.size() >= 4096)
            throw std::length_error("event publications exceed the serial execution bound");
        retired_event_publications.reserve(retired_event_publications.size() + 1);
        EventPublication result;
        constexpr auto maximum = event_publication_budget;
        if (retired_event_publication_bytes > maximum)
            throw std::length_error("event publication metadata peak exceeds project bound");
        result.token.emplace(LayerEventRegistry::prepare_publications(staged,
            maximum - retired_event_publication_bytes, serial_rosters));
        if (result.token->preparation_peak_bytes() > maximum - retired_event_publication_bytes)
            throw std::length_error("event publication metadata peak exceeds project bound");
        if (!layer_property_owners->metadata_within_budget(LayerPropertyOwnerLimits{}.max_metadata_bytes))
            throw std::length_error("joint property/event publication exceeds owning metadata budget");
        if (!LayerEventRegistry::can_commit_publications(*result.token))
            throw std::logic_error("event publication candidate became stale");
        return result;
    }
    void commit_event_publication(EventPublication&& prepared) noexcept {
        if (!prepared.token) return;
        if (!LayerEventRegistry::commit_publications(std::move(*prepared.token))) std::terminate();
        // Commit releases only completed validation scratch. Charge the
        // actual old-value retirement storage that remains owned by this token.
        retired_event_publication_bytes += prepared.token->metadata_bytes();
        retired_event_publications.push_back(std::move(*prepared.token));
    }
    void retire_layer_event_publications() noexcept {
        // Caller uses the existing Runtime serial retirement point. A target
        // destructor cannot enter Scene preparation while these leases retire.
        const bool previous = editing_layer_state;
        editing_layer_state = true;
        native_layer_events.retire_edits(); pending_layer_events.retire_edits();
        if (homing_glyph) homing_glyph->events.retire_edits();
        retired_event_publications.clear();
        retired_event_publication_bytes = 0;
        retire_ordinary_property_publications();
        editing_layer_state = previous;
    }
    struct ActualProjectionWrite { LayerPropertyView owner; const LayerPropertyValue* value=nullptr; };
    struct ActualProjectedBank {
        Scene scene;
        LayerEventRegistry events;
        LayerInteractionStates interactions;
        std::unique_ptr<LayerTree> tree;
        std::vector<SceneNodeId> removed;
        bool changed = false;
        explicit ActualProjectedBank(SceneLimits limits) : scene(limits) {}
    };
    // Ordinary wrapper copy uses the existing actual object/property authority.
    // Actual setters keep their existing wrapper receiver and global Queue.
    // Copying a wrapper duplicates only its independent reported-ID membership;
    // unsupported subtypes never become value-only Scene copies.
    struct ActualWrapperEdit {
        OrdinaryPropertyBindings bindings;
        std::unique_ptr<ActualProjectedBank> current,pending;
        LayerGroupAssignEdit assignment;
        std::optional<LayerTimelineUpdate> registrations;
        LayerTweenOwners tween_owners;
        std::set<SceneNodeId> tween_targets;
        std::set<SceneNodeId> forked;
        std::size_t metadata_bytes=0,registration_preparation_bytes=0;
    };
    std::vector<LayerTreeEntry> qualify_wrapper_copy_source(std::string_view name) const {
        const auto selected=layers.lookup(name);
        const auto current=visible_layer_tree().lookup(name);
        if (!selected || !current || selected->id!=current->id || selected->parent!=scene_root
            || current->parent!=scene_root || !layer_scene.contains(selected->id)
            || (buffered_layers() && !pending_layer_scene.contains(selected->id)))
            throw std::logic_error("wrapper copy requires an installed top-level CURRENT/NEXT receiver");
        const auto root_binding=layer_property_banks.find(selected->id);
        if (!actual_factory || root_binding==layer_property_banks.end() || !root_binding->second.actual_group())
            throw std::logic_error("wrapper copy requires the existing actual ordinary Group producer");
        std::vector<SceneNodeId> ids;
        if (!ordinary_group_graph_supported(selected->id,layer_property_banks,layer_scene,pending_layer_scene,
                native_layer_events,pending_layer_events,&ids))
            throw std::logic_error("wrapper copy rejects unsupported subtype graphs before effects");
        auto source_tree=layers;
        auto source=source_tree.extract_existing_subtree(name);
        if (!source || source->entries.size()!=ids.size())
            throw std::logic_error("wrapper copy requires equal CURRENT/NEXT membership");
        for (const auto& row:source->entries) {
            const auto before=visible_layer_tree().lookup(row.name);
            const auto& binding=layer_property_banks.at(row.id);
            if (!before || before->id!=row.id || before->parent!=row.parent
                || !binding.has_actual_owner() || binding.actual_gpu())
                throw std::logic_error("wrapper copy requires equal ordinary actual membership");
            actual_factory->qualify(binding);
            for (bool pending:{false,true}) {
                if (pending && !buffered_layers()) continue;
                const auto property=pending?binding.next_readonly():binding.current();
                const auto* value=property.value_readonly();
                const auto& scene=pending?pending_layer_scene:layer_scene;
                if (!value || value->animation_state || !scene.contains(row.id))
                    throw std::logic_error("wrapper copy lost an actual selected property");
                if (const auto group=binding.actual_group()) {
                    const auto original=property.group_backlink();
                    if (!original || original->renderer()!=actual_renderer)
                        throw std::logic_error("wrapper Group has no qualified original renderer");
                    const auto children=scene.children(row.id);
                    for (const auto* members:{&group->named_children(pending),&original->named_children(pending)}) {
                        if (members->size()!=children.size())
                            throw std::logic_error("wrapper copy rejects unprojected Group membership");
                        for (const auto child:children) {
                            const auto& child_binding=layer_property_banks.at(child);
                            const auto member=members->find(child_binding.member_key());
                            if (member==members->end() || member->second->identity()!=child_binding.actual_identity())
                                throw std::logic_error("wrapper membership does not name the SAME actual child");
                        }
                    }
                }
            }
        }
        // Check actual/property aliases too: another placement can own the
        // original queue whose next setter would mutate one of these cells.
        return std::move(source->entries);
    }
    std::unique_ptr<ActualProjectedBank> prepare_wrapper_bank(bool pending,std::string_view destination,
            const RetainedLayerSubtree& placement,const std::map<SceneNodeId,SceneNodeId>& origins,
            const OrdinaryPropertyBindings& bindings,const LayerGroupAssignEdit* assignment,
            bool copy_state) {
        auto bank=std::make_unique<ActualProjectedBank>(layer_scene_policy);
        bank->scene.copy_from(pending?pending_layer_scene:layer_scene,SceneRenderStateCopy::shared);
        bank->events=pending?pending_layer_events:native_layer_events;
        bank->interactions=pending?pending_layer_interactions:layer_interactions;
        bank->tree=std::make_unique<LayerTree>(pending?layers:visible_layer_tree());
        const auto old=bank->tree->stage_erase(destination);
        bank->removed=old.removed_ids;bank->events.erase_nodes(old.removed_ids);
        for (const auto id:old.removed_ids) bank->interactions.erase(id);
        bank->tree->restore_existing_subtree(placement);
        std::vector<SceneCheckpointNode> nodes;nodes.reserve(placement.entries.size());
        auto next_sequence=bank->scene.export_checkpoint().next_sequence;
        const auto root_id=placement.entries.front().id;
        for (const auto& row:placement.entries) {
            const auto& binding=bindings.at(row.id);
            const auto property=assignment && row.id==root_id ? assignment->candidate(pending)
                : pending?binding.next_readonly():binding.current();
            const auto* value=property.value_readonly();
            if (!value || !value->event_state || !layer_property_owners->owns(property))
                throw std::logic_error("wrapper projection has no actual selected property");
            auto node=value->node;
            node.properties.z=row.sibling;node.properties.sibling_name=row.sibling_name;node.properties.sibling_kind=row.sibling_kind;
            LayerInteraction state;
            if (copy_state) {
                const auto source_id=origins.at(row.id);
                state=(pending?pending_layer_interactions:layer_interactions).at(source_id);
                node.intermediate_allocation=(pending?pending_layer_scene:layer_scene).node(source_id).intermediate_allocation;
            }
            state.transform=value->transform;state.shader=value->shader;
            state.color_multiply=static_cast<std::int32_t>(value->color_multiply);
            if (const auto original=property.group_backlink()) {
                const auto metadata=original->metadata();
                node.intermediate.enabled=metadata.intermediate_enabled;
                node.intermediate.raw_format=metadata.intermediate_format;
            }
            bank->tree->set_anchor(row.id,value->transform.anchor);
            if (!bank->events.bind(row.id,value->event_state))
                throw std::length_error("wrapper property event alias could not be installed");
            bank->interactions.emplace(row.id,std::move(state));
            if (next_sequence==std::numeric_limits<std::uint64_t>::max())
                throw std::length_error("wrapper Scene creation sequence exhausted");
            nodes.push_back({row.id,std::move(node),row.parent,next_sequence++});
        }
        // This qualified actual wrapper copy explicitly supplies render aliases.
        // Generic Scene value ingress keeps its independent allocation policy.
        // Destination placements still receive fresh, unique creation sequences.
        auto scene_edit=bank->scene.stage_preserved_edit(old.remove_roots,nodes,next_sequence);
        if (!bank->scene.commit_edit(std::move(scene_edit)))
            throw std::logic_error("isolated wrapper Scene projection changed during preparation");
        bank->removed.erase(std::remove_if(bank->removed.begin(),bank->removed.end(),
            [&](auto id){return bank->scene.contains(id);}),bank->removed.end());
        bank->changed=true;return bank;
    }
    void copy_actual_wrapper(std::string_view source_name,std::string_view destination_name,
            bool copy_state,bool assign) {
        require_input_mutation();
        if (homing_glyph || debug_skip_target || layer_tween_sequence)
            throw std::logic_error("wrapper copy during held homing/debug substitution/open tween collection is unsupported");
        const auto source=qualify_wrapper_copy_source(source_name);
        const auto source_id=source.front().id;
        const auto& source_binding=layer_property_banks.at(source_id);
        const auto source_group=source_binding.actual_group();
        const auto destination=layers.lookup(destination_name);
        if (assign) {
            (void)qualify_wrapper_copy_source(destination_name);
            if (destination->id==source_id) return;
            const auto target=layer_property_banks.at(destination->id).actual_group();
            for (const auto& binding:layer_property_banks)
                if (binding.first!=destination->id && binding.second.actual_group()==target)
                    throw std::logic_error("assignment to multiply installed wrapper requires its full placement cohort");
        } else if (destination || visible_layer_tree().lookup(destination_name)) {
            throw std::logic_error("wrapper clone destination already exists");
        }
        const auto destination_path=LayerPath::parse(destination_name,layers.limits());
        if (destination_path.components().size()!=1)
            throw std::logic_error("wrapper copy destination must be top-level");
        // The guard also covers exceptional release of all unpublished leases.
        struct Guard {bool& active;Guard(bool& x):active(x){active=true;}~Guard(){active=false;}} guard(editing_layer_state);
        admit_actual_projection_growth(assign || !buffered_layers(),buffered_layers(),source.size());
        admit_actual_metadata(actual_product(actual_registry_bytes(layer_property_banks),3));
        if (retired_actual_wrappers.size()==4096) throw std::length_error("wrapper retirement bound exceeded");
        retired_actual_wrappers.reserve(retired_actual_wrappers.size()+1);
        if (retired_actual_wrappers.capacity()>4096) throw std::length_error("wrapper retirement capacity exceeded");
        std::size_t old_credit=sizeof(ActualWrapperEdit)+actual_registry_bytes(layer_property_banks);
        actual_add(old_credit,actual_product(forked_layer_states.size(),sizeof(SceneNodeId)*4));
        const auto old_bank=[&](const Scene& scene,const LayerEventRegistry& events,const auto& states,const LayerTree& tree) {
            actual_add(old_credit,sizeof(ActualProjectedBank)+scene.declared_graph_storage_bytes());
            actual_add(old_credit,events.metadata_bytes()+tree.metadata_bytes());
            actual_add(old_credit,states.storage_bytes());
            actual_add(old_credit,actual_product(scene.size(),sizeof(SceneNodeId)));
        };
        if (assign || !buffered_layers()) old_bank(layer_scene,native_layer_events,layer_interactions,visible_layer_tree());
        if (buffered_layers()) old_bank(pending_layer_scene,pending_layer_events,pending_layer_interactions,layers);
        if (assign) actual_add(old_credit,layer_property_banks.at(destination->id).actual_group()->declared_owned_metadata_bytes());
        admit_actual_metadata(old_credit);
        auto edit=std::make_unique<ActualWrapperEdit>();
        edit->bindings=layer_property_banks;edit->forked=forked_layer_states;
        edit->tween_owners=layer_tween_owners;edit->tween_targets=layer_tween_targets;
        auto planned=layers;planned.retain_id_high_water(visible_layer_tree());
        (void)planned.stage_erase(destination_name);
        const auto root_change=planned.stage_replace(destination_name,{},LayerTreeKind::group);
        const auto allocated_root=root_change.leaf_id;
        std::map<SceneNodeId,SceneNodeId> origins;
        origins.emplace(allocated_root,source_id);
        if (copy_state) for (const auto& row:source) if (row.id!=source_id) {
            const auto name=std::string(destination_name)+row.name.substr(source.front().name.size());
            const auto made=planned.stage_replace(name,row.anchor,row.kind);
            origins.emplace(made.leaf_id,row.id);
        }
        auto placement=planned.extract_existing_subtree(destination_name);
        if (!placement || placement->entries.empty()) throw std::logic_error("wrapper placement was not prepared");
        auto new_root=allocated_root;
        if (assign) {
            new_root=destination->id;
            origins.erase(allocated_root);origins.emplace(new_root,source_id);
            for (auto& row:placement->entries) {
                if (row.id==allocated_root) row.id=new_root;
                if (row.parent==allocated_root) row.parent=new_root;
            }
            const auto target=edit->bindings.at(new_root).actual_group();
            edit->assignment=target->prepare_assignment(*source_group);
            edit->bindings.at(new_root).set_group_current_only(source_binding.current_only());
        } else {
            auto registration=actual_factory->clone_group(new_root,source_binding,copy_state);
            registration.set_deep_domain(source_binding.deep_domain());
            registration.set_producer(OrdinaryLayerProducer::plain_group,placement->entries.front().sibling_kind==SiblingKeyKind::numeric
                ? std::to_string(placement->entries.front().sibling) : placement->entries.front().sibling_name);
            // Property/Event installation below is the single publication route;
            // this map copy retains the actual ctor/assignment receiver itself.
            edit->bindings.emplace(new_root,registration.binding());
            credit_actual_owner(registration.binding());
        }
        for (const auto& row:placement->entries) if (row.id!=new_root) {
            auto child=layer_property_banks.at(origins.at(row.id));
            child.set_producer(child.producer(),row.sibling_kind==SiblingKeyKind::numeric?std::to_string(row.sibling):row.sibling_name);
            if (!edit->bindings.emplace(row.id,std::move(child)).second)
                throw std::logic_error("new wrapper child placement reused a live identity");
        }
        if(copy_state) {
            const auto source_key=layer_tween_owner_key(source_id,edit->tween_owners);
            const auto destination_key=assign?layer_tween_owner_key(new_root,edit->tween_owners):new_root;
            if(!assign) {
                if(edit->tween_owners.size()>=LayerPropertyOwners::maximum_owners)
                    throw std::length_error("cloned wrapper tween owner registry exceeds its bound");
                edit->tween_owners.emplace(destination_key,LayerTweenOwnerLease{edit->bindings.at(new_root).actual_object(),source_binding.current_only()});
            }
            edit->tween_owners.at(destination_key).current_only=source_binding.current_only();
            edit->registration_preparation_bytes=layer_timeline.registration_copy_preparation_bytes(source_key,destination_key);
            admit_actual_metadata(edit->registration_preparation_bytes);
            edit->registrations.emplace(layer_timeline.stage_copy_registrations(source_key,destination_key));
            if(edit->registrations->owns_target(destination_key))edit->tween_targets.insert(destination_key);
        }
        const auto* assignment=assign?&edit->assignment:nullptr;
        if (assign || !buffered_layers()) edit->current=prepare_wrapper_bank(false,destination_name,
            *placement,origins,edit->bindings,assignment,copy_state);
        if (buffered_layers()) edit->pending=prepare_wrapper_bank(true,destination_name,
            *placement,origins,edit->bindings,assignment,copy_state);
        const auto& current_scene=edit->current?edit->current->scene:layer_scene;
        const auto& next_scene=edit->pending?edit->pending->scene:current_scene;
        for (auto it=edit->bindings.begin();it!=edit->bindings.end();) {
            if (!current_scene.contains(it->first) && !next_scene.contains(it->first)) {
                edit->forked.erase(it->first);it=edit->bindings.erase(it);
            } else ++it;
        }
        for (const auto& row:placement->entries) {
            const auto& binding=edit->bindings.at(row.id);
            const bool distinct=assign && row.id==new_root
                ? !edit->assignment.candidate(false).same_owner(edit->assignment.candidate(true)) : binding.distinct();
            if (distinct) edit->forked.insert(row.id);else edit->forked.erase(row.id);
        }
        auto publication=prepare_event_publication({edit->current?&edit->current->events:nullptr,
            edit->pending?&edit->pending->events:nullptr});
        precheck_actual_projection(publication);
        const std::vector<ActualProjectionWrite> no_writes;
        admit_actual_projection_peak(edit->current.get(),edit->pending.get(),no_writes);
        edit->metadata_bytes=sizeof(ActualWrapperEdit)+actual_registry_bytes(edit->bindings)
            +edit->assignment.declared_metadata_bytes();
        actual_add(edit->metadata_bytes,edit->registration_preparation_bytes);
        actual_add(edit->metadata_bytes,actual_product(edit->forked.size(),sizeof(SceneNodeId)*4));
        actual_add(edit->metadata_bytes,actual_product(edit->tween_owners.size(),sizeof(LayerTweenOwners::value_type)+3*sizeof(void*)));
        actual_add(edit->metadata_bytes,actual_product(edit->tween_targets.size(),sizeof(SceneNodeId)+3*sizeof(void*)));
        for (const auto* bank:{edit->current.get(),edit->pending.get()}) if (bank) {
            actual_add(edit->metadata_bytes,sizeof(ActualProjectedBank)+bank->scene.declared_graph_storage_bytes());
            actual_add(edit->metadata_bytes,bank->events.metadata_bytes()+bank->tree->metadata_bytes());
            actual_add(edit->metadata_bytes,bank->interactions.storage_bytes());
            actual_add(edit->metadata_bytes,actual_product(bank->removed.capacity(),sizeof(SceneNodeId)));
        }
        edit->metadata_bytes=std::max(edit->metadata_bytes,old_credit);
        admit_actual_metadata(edit->metadata_bytes);
        if (assign && !edit->bindings.at(new_root).actual_group()->can_commit_assignment(edit->assignment))
            throw std::logic_error("wrapper assignment changed before joint publication");
        if(edit->registrations && !layer_timeline.can_commit(*edit->registrations))
            throw std::logic_error("wrapper Queue membership reservation changed before publication");
        if(edit->registrations && !layer_timeline.commit(std::move(*edit->registrations)))std::terminate();
        if (assign && !edit->bindings.at(new_root).actual_group()->commit_assignment(std::move(edit->assignment))) std::terminate();
        commit_actual_projection(edit->current,edit->pending,std::move(publication));
        if (edit->pending) layers.swap(*edit->pending->tree);
        publish_ordinary_bindings(edit->bindings);publish_ordinary_forks(edit->forked);
        layer_tween_owners.swap(edit->tween_owners);layer_tween_targets.swap(edit->tween_targets);
        retired_actual_wrappers.push_back(std::move(edit));
    }
    // Only prepared values belonging to actual bound properties enter here.
    // Group SetSurface preserves membership; topology is prepared separately
    // for GoNext from the actual registry's original-backlink edge manifest.
    std::unique_ptr<ActualProjectedBank> prepare_actual_property_projection(
            bool pending,const std::vector<ActualProjectionWrite>& writes) {
        if (pending && !buffered_layers()) return {};
        auto candidate=std::make_unique<ActualProjectedBank>(layer_scene_policy);
        candidate->scene.copy_from(pending ? pending_layer_scene : layer_scene,SceneRenderStateCopy::shared);
        candidate->events=pending ? pending_layer_events : native_layer_events;
        candidate->interactions=pending ? pending_layer_interactions : layer_interactions;
        for (const auto& write : writes) {
            if (!write.owner.valid() || !layer_property_owners->owns(write.owner))
                throw std::logic_error("actual projection has a foreign property authority");
            if (!write.value || !write.value->event_state || write.value->event_state!=write.owner.event_state())
                throw std::logic_error("actual projection changed its property event cell");
            if (write.owner.group_backlink() && write.value->node.kind!=SceneNodeKind::group)
                throw std::logic_error("actual Group projection cannot become an ordinary image");
            for (const auto& binding : layer_property_banks) {
                if (!candidate->scene.contains(binding.first)) continue;
                const auto selected=pending ? binding.second.next_readonly() : binding.second.current();
                if (!selected.same_owner(write.owner)) continue;
                if (!candidate->events.bind(binding.first,write.value->event_state))
                    throw std::logic_error("actual Scene projection could not bind its property event holder");
                const auto state=candidate->interactions.find(binding.first);
                if (state==candidate->interactions.end())
                    throw std::logic_error("actual Scene projection lacks its installed interaction owner");
                update_bank_node(candidate->scene,binding.first,write.value->node);
                state->second.transform=write.value->transform;
                state->second.shader=write.value->shader;
                state->second.color_multiply=static_cast<std::int32_t>(write.value->color_multiply);
                candidate->changed=true;
            }
        }
        // Existing Scene validation, event publication and Runtime budget
        // admission are completed by the caller before the actual bank commit.
        return candidate;
    }
    static void precheck_actual_projection(const EventPublication& events) {
        if (events.token && !LayerEventRegistry::can_commit_publications(*events.token))
            throw std::logic_error("actual Group Scene/event projection became stale");
    }
    void commit_actual_projection(std::unique_ptr<ActualProjectedBank>& current,
            std::unique_ptr<ActualProjectedBank>& pending,EventPublication&& events) noexcept {
        commit_event_publication(std::move(events));
        if (current && current->changed) {
            layer_scene.swap(current->scene);
            native_layer_events.swap(current->events);
            layer_interactions.swap(current->interactions);
            if(current->tree) {
                if(buffered_layers()) current_layers.swap(*current->tree);else layers.swap(*current->tree);
                layer_input.erase_nodes(current->removed);
            }
        }
        if (pending && pending->changed) {
            pending_layer_scene.swap(pending->scene);
            pending_layer_events.swap(pending->events);
            pending_layer_interactions.swap(pending->interactions);
            layer_publication_pending=true;
        }
    }
    // Called inside R's editing guard with the REAL wrapper receiver. The
    // supplied source may be its warm CURRENT alias; it is not the receiver.
    void publish_actual_group_surface(const std::shared_ptr<LayerGroupOwner>& receiver,
                                     SurfaceSource source) {
        if (!receiver || !layer_property_owners->owns(receiver->property(false)))
            throw std::logic_error("actual Group receiver belongs to another Runtime generation");
        struct Projection final : ActualGroupProjectionBridge {
            Impl& runtime;
            std::unique_ptr<ActualProjectedBank> current,pending;
            EventPublication events;
            explicit Projection(Impl& owner) : runtime(owner) {}
            void prepare_surface(const std::shared_ptr<LayerGroupOwner>& group,
                                 const LayerGroupSurfaceEdit& edit) override {
                // G candidate(bool) borrows these genuine prepared values.
                // Every pointer is consumed before this token commits; neither
                // a field pointer nor a detached snapshot bank escapes.
                // Trusted pure upper-bound admission precedes preview copies
                // and both Scene/event/interaction allocations. Exact capacities
                // are re-admitted below before any property/cell publication.
                runtime.admit_actual_projection_growth(true,runtime.buffered_layers(),2);
                std::vector<ActualProjectionWrite> writes;
                if (!edit.candidate(false) || !edit.candidate(true))
                    throw std::logic_error("actual Group token has no prepared property value");
                writes.push_back({group->property(false),edit.candidate(false)});
                if (!group->property(false).same_owner(group->property(true)))
                    writes.push_back({group->property(true),edit.candidate(true)});
                current=runtime.prepare_actual_property_projection(false,writes);
                pending=runtime.prepare_actual_property_projection(true,writes);
                events=runtime.prepare_event_publication({current ? &current->events : nullptr,
                    pending ? &pending->events : nullptr});
                runtime.precheck_actual_projection(events);
                // REQUIRED factory/retirement service admission includes these
                // exact candidate Scene/event/interaction and preview capacities.
                runtime.admit_actual_projection_peak(current.get(),pending.get(),writes);
            }
            void prepare_next(const std::shared_ptr<LayerGroupOwner>&,
                              const LayerGroupPublication&) override {
                throw std::logic_error("surface projection is not a parent NEXT projection");
            }
            void commit_prepared() noexcept override {
                runtime.commit_actual_projection(current,pending,std::move(events));
            }
        } projection(*this);
        // REQUIRED G/Main member: one trusted-budget ActualGroupConsumers owner.
        // The r3 amendment retains its actual token before the no-throw joint
        // Scene/event projection. R retains source/edit finish ownership.
        actual_group_consumers.set_surface(receiver,std::move(source),&projection);
    }

    bool has_actual_group_domain() const noexcept {
        for(const auto& item:layer_property_banks)if(item.second.actual_group())return true;
        return false;
    }
    static constexpr std::size_t maximum_actual_metadata=64*1024*1024;
    static constexpr std::size_t maximum_actual_objects=16384;
    std::shared_ptr<ActualCpuLayerRenderer> actual_renderer;
    std::unique_ptr<ActualLayerFactory> actual_factory;
    std::vector<std::weak_ptr<LayerOwnedChild>> actual_object_credit;
    std::vector<LayerGroupBindingsEdit> retired_actual_bindings;
    std::vector<std::unique_ptr<ActualWrapperEdit>> retired_actual_wrappers;
    mutable std::vector<std::unique_ptr<ActualGroupWarmOutputs>> retired_actual_warm;
    std::size_t actual_preparation_limit=maximum_actual_metadata;
    ActualGroupConsumers actual_group_consumers{[this](const auto& peak,const auto* surface,const auto* publication) {
        const auto old=actual_group_consumers.peak();
        std::size_t projected=peak.wrapper_bytes;actual_add(projected,peak.declared_token_bytes);
        std::size_t existing=old.wrapper_bytes;actual_add(existing,old.declared_token_bytes);
        if (projected<existing) throw std::logic_error("actual consumer credit regressed");
        std::size_t extra=projected-existing;
        if (surface) actual_add(extra,surface->declared_metadata_bytes());
        if (publication) actual_add(extra,publication->declared_metadata_bytes());
        admit_actual_metadata(extra);
    }};
    ActualLayerRetirements actual_layer_retirements{[this](const auto& peak,const auto*) {
        const auto old=actual_layer_retirements.peak();
        auto projected=peak.wrapper_bytes;actual_add(projected,peak.registry_node_bytes);
        auto existing=old.wrapper_bytes;actual_add(existing,old.registry_node_bytes);
        if (projected<existing) throw std::logic_error("actual node retirement credit regressed");
        admit_actual_metadata(projected-existing);
    }};
    static void actual_add(std::size_t& total,std::size_t n) {
        if (n>std::numeric_limits<std::size_t>::max()-total)
            throw std::length_error("actual layer declared metadata overflow");
        total+=n;
    }
    static std::size_t actual_product(std::size_t n,std::size_t width) {
        if (n>std::numeric_limits<std::size_t>::max()/width)
            throw std::length_error("actual layer declared array overflow");
        return n*width;
    }
    static std::size_t actual_registry_bytes(const OrdinaryPropertyBindings& values) {
        auto bytes=actual_product(values.size(),sizeof(OrdinaryPropertyBindings::value_type));
        for (const auto& entry:values) actual_add(bytes,entry.second.member_key().capacity());
        return bytes;
    }
    std::size_t actual_owner_storage_bytes(bool include_timeline_reports=true) const {
        auto bytes=actual_product(actual_object_credit.capacity(),sizeof(std::weak_ptr<LayerOwnedChild>));
        actual_add(bytes,sizeof(ordinary_event_qualification));
        actual_add(bytes,sizeof(refresh_bindings));
        actual_add(bytes,actual_product(layer_tween_owners.size(),sizeof(LayerTweenOwners::value_type)+3*sizeof(void*)));
        if(include_timeline_reports)actual_add(bytes,layer_timeline.reported_registration_metadata_bytes());
        if (actual_renderer) actual_add(bytes,sizeof(ActualCpuLayerRenderer));
        if (actual_factory) actual_add(bytes,sizeof(ActualLayerFactory)+sizeof(EngineCharset));
        for (const auto& credit:actual_object_credit) if (const auto owner=credit.lock()) {
            if (const auto group=std::dynamic_pointer_cast<LayerGroupOwner>(owner))
                actual_add(bytes,group->declared_owned_metadata_bytes());
            else if (std::dynamic_pointer_cast<LayerPropertyChild>(owner)) actual_add(bytes,sizeof(LayerPropertyChild));
            else if (std::dynamic_pointer_cast<LayerGpuOwner>(owner)) actual_add(bytes,sizeof(LayerGpuOwner));
            else if (std::dynamic_pointer_cast<LayerEmoteOwner>(owner)) actual_add(bytes,sizeof(LayerEmoteOwner));
            else throw std::logic_error("actual ordinary credit contains an unqualified subtype");
        }
        const auto nodes=actual_layer_retirements.peak();
        actual_add(bytes,nodes.wrapper_bytes);actual_add(bytes,nodes.registry_node_bytes);
        const auto consumers=actual_group_consumers.peak();
        actual_add(bytes,consumers.wrapper_bytes);actual_add(bytes,consumers.declared_token_bytes);
        actual_add(bytes,actual_product(retired_actual_bindings.capacity(),sizeof(LayerGroupBindingsEdit)));
        for (const auto& token:retired_actual_bindings) actual_add(bytes,token.declared_metadata_bytes());
        actual_add(bytes,actual_product(retired_actual_wrappers.capacity(),sizeof(std::unique_ptr<ActualWrapperEdit>)));
        for (const auto& edit:retired_actual_wrappers) actual_add(bytes,edit->metadata_bytes);
        actual_add(bytes,actual_product(retired_actual_warm.capacity(),sizeof(std::unique_ptr<ActualGroupWarmOutputs>)));
        for (const auto& warm:retired_actual_warm) actual_add(bytes,warm->declared_metadata_bytes());
        return bytes;
    }
    void admit_actual_metadata(std::size_t candidate) const {
        auto bytes=layer_property_owners->stats().total_metadata_bytes;
        actual_add(bytes,actual_registry_bytes(layer_property_banks));
        actual_add(bytes,actual_owner_storage_bytes());
        actual_add(bytes,native_layer_events.metadata_bytes());actual_add(bytes,pending_layer_events.metadata_bytes());
        actual_add(bytes,retired_event_publication_bytes);
        actual_add(bytes,actual_product(retired_event_publications.capacity(),sizeof(LayerEventRegistryEdit)));
        actual_add(bytes,actual_product(retired_layer_property_edits.capacity(),sizeof(LayerPropertyEdit)));
        actual_add(bytes,actual_product(retired_layer_property_views.capacity(),sizeof(LayerPropertyView)));
        actual_add(bytes,layer_scene.declared_graph_storage_bytes());
        actual_add(bytes,pending_layer_scene.declared_graph_storage_bytes());
        actual_add(bytes,layer_interactions.storage_bytes()+pending_layer_interactions.storage_bytes());
        actual_add(bytes,candidate);
        if (bytes>std::min(maximum_actual_metadata,actual_preparation_limit))
            throw std::length_error("actual Group live/candidate/retirement metadata peak exceeded");
    }
    void admit_actual_projection_growth(bool current,bool pending,std::size_t writes) const {
        std::size_t extra=sizeof(ActualProjectedBank)*((current?1U:0U)+(pending?1U:0U));
        const auto bank=[&](const Scene& scene,const auto& states,const auto& events) {
            actual_add(extra,actual_product(scene.declared_graph_storage_bytes(),8));
            actual_add(extra,actual_product(states.storage_bytes(),8));
            actual_add(extra,actual_product(events.metadata_bytes(),8));
        };
        if (current) bank(layer_scene,layer_interactions,native_layer_events);
        if (pending && buffered_layers()) bank(pending_layer_scene,pending_layer_interactions,pending_layer_events);
        actual_add(extra,actual_product(writes,sizeof(ActualProjectionWrite)));
        actual_add(extra,actual_product(layer_property_banks.size(),
            8*(sizeof(LayerTreeEntry)+sizeof(SceneCheckpointNode)+sizeof(SceneNodeId))));
        for(const auto& item:layers.entries()) actual_add(extra,actual_product(item.second.name.capacity()+item.second.sibling_name.capacity(),8));
        // The property factory independently pre-admits each exact prepared
        // value. This upper credit precedes all Scene/event preview copies.
        admit_actual_metadata(extra);
    }
    void admit_actual_projection_peak(const ActualProjectedBank* current,const ActualProjectedBank* pending,
            const std::vector<ActualProjectionWrite>& writes) const {
        std::size_t extra=actual_product(writes.capacity(),sizeof(ActualProjectionWrite));
        for (const auto* bank:{current,pending}) if (bank) {
            actual_add(extra,sizeof(ActualProjectedBank));actual_add(extra,bank->scene.declared_graph_storage_bytes());
            actual_add(extra,bank->events.metadata_bytes());
            actual_add(extra,bank->interactions.storage_bytes());
            actual_add(extra,actual_product(bank->removed.capacity(),sizeof(SceneNodeId)));
            if(bank->tree) {
                actual_add(extra,sizeof(LayerTree));
                actual_add(extra,actual_product(bank->tree->entries().size(),sizeof(std::pair<const std::string,LayerTreeEntry>)));
                for(const auto& entry:bank->tree->entries()) {
                    actual_add(extra,entry.first.capacity());actual_add(extra,entry.second.name.capacity());
                    actual_add(extra,entry.second.sibling_name.capacity());
                }
            }
        }
        admit_actual_metadata(extra);
    }
    ActualLayerFactory& actual_layer_factory() {
        if (!actual_factory) {
            admit_actual_metadata(sizeof(ActualLayerFactory)+sizeof(ActualCpuLayerRenderer)+sizeof(EngineCharset));
            (void)surface_cache(); // Existing REAL cache; no detached output authority.
            actual_renderer=std::make_shared<ActualCpuLayerRenderer>(surfaces,
                std::dynamic_pointer_cast<SceneIntermediateRenderer>(rebuild_options.layer_gpu_renderer));
            auto charset=std::make_shared<const EngineCharset>(script_charset);
            actual_factory=std::make_unique<ActualLayerFactory>(layer_property_owners,actual_renderer,
                std::move(charset),[this](std::size_t bytes){admit_actual_metadata(bytes);},rebuild_options.layer_gpu_renderer);
        }
        return *actual_factory;
    }
    void credit_actual_owner(const ActualLayerBinding& binding) {
        auto object=binding.actual_object();
        for (const auto& record:actual_object_credit) if (const auto owner=record.lock())
            if (owner->identity()==object->identity()) return;
        if (actual_object_credit.size()==maximum_actual_objects)
            throw std::length_error("actual owner accounting catalogue exceeded its bound");
        if (actual_object_credit.capacity()==actual_object_credit.size()) {
            admit_actual_metadata(actual_product(maximum_actual_objects,sizeof(std::weak_ptr<LayerOwnedChild>)));
            std::vector<std::weak_ptr<LayerOwnedChild>> prepared;
            prepared.reserve(actual_object_credit.size()+1);
            if (prepared.capacity()>maximum_actual_objects)
                throw std::length_error("actual owner credit capacity exceeded its bound");
            admit_actual_metadata(actual_product(prepared.capacity(),sizeof(std::weak_ptr<LayerOwnedChild>)));
            prepared.insert(prepared.end(),actual_object_credit.begin(),actual_object_credit.end());
            actual_object_credit.swap(prepared);
        }
        actual_object_credit.push_back(object); // Credit-only weak record; NEVER lookup/authority.
    }
    void retire_actual_publications() noexcept {
        actual_group_consumers.retire();retired_actual_bindings.clear();retired_actual_warm.clear();
        retired_actual_wrappers.clear();
        actual_layer_retirements.retire();
        actual_object_credit.erase(std::remove_if(actual_object_credit.begin(),actual_object_credit.end(),
            [](const auto& value){return value.expired();}),actual_object_credit.end());
    }
    bool has_retained_actual_owners() const {
        // Safe-point only: all consumer/property/event retirement tokens have
        // already been dropped. Count real internal handles, not equal DTOs.
        for(const auto& credit:actual_object_credit) if(const auto object=credit.lock()) {
            std::size_t expected=1; // this local weak lock
            const auto registry=[&](const ActualLayerBinding& binding) {
                if(binding.actual_identity()==object->identity()) ++expected;
                if(const auto group=binding.actual_group()) {
                    if(group.get()==object.get() && group->has_external_property_leases()) expected=0;
                }
            };
            for(const auto& item:layer_property_banks) registry(item.second);
            actual_layer_retirements.for_each_binding(registry);
            if(!expected) return true;
            for(const auto& other:actual_object_credit) if(const auto parent=other.lock())
                if(const auto group=std::dynamic_pointer_cast<LayerGroupOwner>(parent))
                    group->for_each_retained_child([&](const auto& child) {
                        if(child->identity()==object->identity()) ++expected;
                    });
            if(static_cast<std::size_t>(object.use_count())>expected) return true;
        }
        return false;
    }
    void retire_actual_renderer_generation() noexcept {
        if(actual_renderer) actual_renderer->retire();
    }
    void stop_retired_surface_workers() {
        // Never called while the PreparedOwnerReset publication lock is held.
        if(surfaces) surfaces->shutdown();
    }

    struct ActualDomainEdit {
        struct NewGroup {
            SceneNodeId id=scene_root;
            ActualLayerRegistration registration;
            LayerPropertyView current,next;
            LayerGroupOwner::Children current_members,next_members;
            LayerGroupMetadata metadata;
            bool shared=false;
        };
        struct ExistingGroup {
            std::shared_ptr<LayerGroupOwner> owner;
            LayerGroupBindingsEdit token;
        };
        Impl& runtime;
        OrdinaryPropertyBindings& bindings;
        LayerEventRegistry& current_events;
        LayerEventRegistry& next_events;
        std::vector<NewGroup> fresh;
        std::vector<ExistingGroup> existing;
        std::vector<LayerPropertyView> exited;
        bool finished=false;
        ActualDomainEdit(Impl& r,OrdinaryPropertyBindings& b,LayerEventRegistry& c,LayerEventRegistry& n)
            :runtime(r),bindings(b),current_events(c),next_events(n) {}
        void merge(std::vector<LayerPropertyWrite>& writes) {
            const auto edit_value=[&](const LayerPropertyView& view) -> LayerPropertyValue& {
                const auto found=std::find_if(writes.begin(),writes.end(),[&](const auto& w){return w.owner.same_owner(view);});
                if (found!=writes.end()) return found->value;
                writes.push_back({view,view.snapshot()});return writes.back().value;
            };
            for (const auto& view:exited) edit_value(view).group_backlink.reset();
            for (const auto& group:fresh) for (const auto& view:{group.current,group.next}) {
                auto& value=edit_value(view);
                value.group_backlink=group.registration.binding().actual_group();
                // A freshly qualified plain Group has a supported empty Source
                // supplier; its legacy Scene cell used unsupported before activation.
                if (value.node.kind==SceneNodeKind::group
                    && value.surface.availability==LayerSurfaceAvailability::unsupported
                    && !value.surface.image && !value.surface.source_owner
                    && !value.node.image && !value.node.source_owner)
                    value.surface.availability=LayerSurfaceAvailability::absent;
            }
        }
        void prepare(const LayerPropertyEdit* properties) {
            if (!fresh.empty() && !properties)
                throw std::logic_error("actual activation is missing its same-token property recipes");
            for (auto& group:fresh) {
                auto owner=group.registration.binding().actual_group();
                owner->initialize_prepared_aliases(group.current,group.next,std::move(group.current_members),
                    std::move(group.next_members),std::move(group.metadata),group.shared,*properties);
                runtime.actual_layer_factory().bind_prepared_candidate(std::move(group.registration),bindings,
                    runtime.buffered_layers()?next_events:current_events,
                    runtime.buffered_layers()?ActualLayerPhase::next:ActualLayerPhase::current,*properties);
            }
            runtime.admit_actual_metadata(metadata_bytes());
        }
        void precheck() const {
            for (const auto& group:existing)
                if (!group.owner->can_commit_bindings(group.token))
                    throw std::logic_error("actual membership publication became stale");
        }
        void commit() noexcept {
            for (auto& group:existing) {
                if (!group.owner->commit_bindings(std::move(group.token))) std::terminate();
                runtime.retired_actual_bindings.push_back(std::move(group.token));
            }
            finished=true;
        }
        std::size_t metadata_bytes() const {
            std::size_t bytes=sizeof(*this);
            actual_add(bytes,actual_product(fresh.capacity(),sizeof(NewGroup)));
            actual_add(bytes,actual_product(existing.capacity(),sizeof(ExistingGroup)));
            actual_add(bytes,actual_product(exited.capacity(),sizeof(LayerPropertyView)));
            for (const auto& group:fresh)
                actual_add(bytes,LayerGroupOwner::declared_membership_bytes(group.current_members,group.next_members));
            for (const auto& group:existing) actual_add(bytes,group.token.declared_metadata_bytes());
            return bytes;
        }
        std::shared_ptr<LayerOwnedChild> object(SceneNodeId id) const {
            for (const auto& group:fresh) if (group.id==id) return group.registration.binding().actual_object();
            const auto found=bindings.find(id);
            if (found==bindings.end() || !found->second.has_actual_owner())
                throw std::logic_error("actual membership has no real factory owner");
            return found->second.actual_object();
        }
    };
    bool ordinary_group_graph_supported(SceneNodeId root,const OrdinaryPropertyBindings& bindings,
            const Scene& current,const Scene& next,const LayerEventRegistry& current_events,
            const LayerEventRegistry& next_events,std::vector<SceneNodeId>* catalogue=nullptr) const {
        // This is a strict creation-provenance gate, never Scene-kind subtype
        // inference. Existing raw banks count ONLY with their original producer.
        std::array<SceneNodeId,Scene::maximum_checkpoint_nodes*2> seen{};std::size_t used=0;
        std::array<SceneNodeId,Scene::maximum_checkpoint_nodes> path{};
        const auto bank=[&](const Scene& scene,const LayerEventRegistry& events,bool pending) {
            const auto visit=[&](const auto& self,SceneNodeId id,std::size_t depth)->bool {
                if (depth==path.size() || std::find(path.begin(),path.begin()+depth,id)!=path.begin()+depth) return false;
                path[depth]=id;
                const auto found=bindings.find(id);
                if (found==bindings.end() || found->second.producer()==OrdinaryLayerProducer::coordinator) return false;
                const auto property=pending?found->second.next_readonly():found->second.current();
                const auto* value=property.value_readonly();
                if (!layer_property_owners->owns(property) || !value || !value->event_state
                    || value->animation_state || events.holder(id)!=value->event_state) return false;
                if (found->second.producer()==OrdinaryLayerProducer::plain_group) {
                    if (value->node.kind!=SceneNodeKind::group || scene.node(id).kind!=SceneNodeKind::group) return false;
                    if (!value->group_backlink.expired() && !found->second.actual_group()) return false;
                } else if (found->second.producer() == OrdinaryLayerProducer::emote) {
                    if (!found->second.actual_emote() || !value->emote_surface) return false;
                } else if ((value->node.kind!=SceneNodeKind::image && value->node.kind!=SceneNodeKind::solid)
                    || !value->group_backlink.expired()) return false;
                if (std::find(seen.begin(),seen.begin()+used,id)==seen.begin()+used) {
                    if (used==seen.size()) return false;
                    seen[used++]=id;
                }
                const auto children=scene.children(id);
                for (const auto child:children) {
                    const auto candidate=bindings.find(child);
                    if (candidate==bindings.end()) return false;
                    // Membership identity and execution order are independent.
                    // The actual Runtime consumer uses this real Scene order.
                    if (!self(self,child,depth+1)) return false;
                }
                return true;
            };
            return !scene.contains(root) || visit(visit,root,0);
        };
        if (!current.contains(root) && !next.contains(root)) return false;
        if (!bank(current,current_events,false) || (buffered_layers() && !bank(next,next_events,true))) return false;
        if (catalogue) for (std::size_t i=0;i<used;++i)
            if (std::find(catalogue->begin(),catalogue->end(),seen[i])==catalogue->end()) catalogue->push_back(seen[i]);
        return true;
    }
    bool actual_groups_match_live(const Scene& current,const Scene& next,
            const LayerEventRegistry& current_events,const LayerEventRegistry& next_events) const {
        if (std::none_of(layer_property_banks.begin(),layer_property_banks.end(),
                [](const auto& item) { return bool(item.second.actual_group()); })) return true;
        if (homing_glyph || active_glyph_homing || !actual_factory) return false;
        const auto members_match=[&](const Scene& scene,SceneNodeId id,const LayerGroupOwner::Children& members) {
            if (!scene.contains(id)) return members.empty();
            const auto children=scene.children(id);
            if (members.size()!=children.size()) return false;
            for (const auto child:children) {
                const auto found=layer_property_banks.find(child);
                if (found==layer_property_banks.end() || !found->second.has_actual_owner()) return false;
                const auto member=members.find(found->second.member_key());
                if (member==members.end() || member->second!=found->second.actual_object()) return false;
            }
            return true;
        };
        for (const auto& binding:layer_property_banks) {
            if (!binding.second.actual_group()
                || (!current.contains(binding.first) && !next.contains(binding.first))) continue;
            std::vector<SceneNodeId> selected;
            if (!ordinary_group_graph_supported(binding.first,layer_property_banks,
                    current,next,current_events,next_events,&selected)) return false;
            const bool render=binding.second.deep_domain();
            for (const auto id:selected) {
                const auto found=layer_property_banks.find(id);
                if (found==layer_property_banks.end() || !found->second.has_actual_owner()
                    || !actual_factory->owns(found->second)
                    || (render && !found->second.deep_domain())) return false;
                const auto group=found->second.actual_group();
                if (!group) continue;
                const auto& source=current.contains(id)?current:next;
                const auto& node=source.node(id);
                const auto meta=group->metadata();
                if (meta.intermediate_enabled!=node.intermediate.enabled
                    || meta.intermediate_format!=node.intermediate.raw_format) return false;
                if (meta.intermediate_enabled && rebuild_options.layer_gpu_renderer
                    && !group->intermediate_layer(false)) return false;
                if (!members_match(current,id,group->named_children(false))) return false;
                if (buffered_layers()) {
                    if (!members_match(next,id,group->named_children(true))) return false;
                } else if (&group->named_children(false)!=&group->named_children(true)) return false;
            }
        }
        return true;
    }
    LayerSurfaceAlias completed_actual_warm(const Scene& scene,SceneNodeId id) const {
        if (!scene.contains(id)) return {LayerSurfaceAvailability::absent,{},{}};
        const auto output=scene.completed_surface_output(id);
        if (!output) return {LayerSurfaceAvailability::absent,{},{}};
        if (!actual_renderer || output->source->editing())
            throw std::logic_error("ordinary activation output lacks its completed real renderer authority");
        const auto sample=output->source->sample(); // Owned lease only, not a pixel read or render.
        if (!sample.rgba || sample.owner!=output->source || sample.revision!=output->source->revision()
            || actual_renderer->sources()->source_for_image(sample.rgba)!=output->source)
            throw std::logic_error("ordinary activation output belongs to another Source ledger");
        return {LayerSurfaceAvailability::available,{},output->source};
    }
    std::unique_ptr<ActualDomainEdit> prepare_actual_domain(OrdinaryPropertyBindings& bindings,
            const Scene& current,const Scene& next,LayerEventRegistry& current_events,
            LayerEventRegistry& next_events,SceneNodeId activate=scene_root,bool native_render=true,
            const std::map<SceneNodeId,bool>* membership_recipe=nullptr) {
        if(activate==scene_root && (!membership_recipe || membership_recipe->empty())
            && std::none_of(bindings.begin(),bindings.end(),[](const auto& item){return bool(item.second.actual_group());})) return {};
        std::vector<SceneNodeId> roots,ids,native_ids;
        // Admit before the real construction catalogue, strings, wrapper maps
        // and validation helper storage. Existing metadata stays fully charged.
        admit_actual_metadata(actual_product(Scene::maximum_checkpoint_nodes*2,
            sizeof(SceneNodeId)+sizeof(ActualDomainEdit::NewGroup)+sizeof(ActualDomainEdit::ExistingGroup)));
        roots.reserve(bindings.size()+1);ids.reserve(Scene::maximum_checkpoint_nodes*2);
        for (const auto& binding:bindings) if (binding.second.actual_group()
            && (current.contains(binding.first)||next.contains(binding.first))) roots.push_back(binding.first);
        if (activate!=scene_root && std::find(roots.begin(),roots.end(),activate)==roots.end()) roots.push_back(activate);
        if(membership_recipe) for(const auto& row:*membership_recipe)
            if(std::find(roots.begin(),roots.end(),row.first)==roots.end()) roots.push_back(row.first);
        if (roots.empty()) return {};
        bool supported=!homing_glyph && !active_glyph_homing;
        for (const auto id:roots) {
            std::vector<SceneNodeId> selected;
            if (!ordinary_group_graph_supported(id,bindings,current,next,current_events,next_events,&selected)) {
                if (id==activate) throw std::logic_error("ordinary Group deep mutation rejects this mixed/unknown producer graph");
                supported=false;break;
            }
            const auto root_binding=bindings.find(id);
            const auto render=membership_recipe || (id==activate && native_render) || (root_binding!=bindings.end() && root_binding->second.deep_domain());
            for (const auto child:selected) {
                if (std::find(ids.begin(),ids.end(),child)==ids.end()) ids.push_back(child);
                if (render && std::find(native_ids.begin(),native_ids.end(),child)==native_ids.end()) native_ids.push_back(child);
            }
        }
        if(!supported && membership_recipe)
            throw std::logic_error("explicit actual slot membership graph is outside the ordinary construction domain");
        auto result=std::make_unique<ActualDomainEdit>(*this,bindings,current_events,next_events);
        if (!supported) {
            // Explicitly revoke the ENTIRE actual coordinator domain. Foreign
            // property aliases cannot leave another active Group misqualified.
            // Same property/event cells, scalar/surface/cache aliases and IDs
            // remain; only the unsupported Group backlink capability is removed.
            for (auto it=bindings.begin();it!=bindings.end();) {
                if (!it->second.has_actual_owner() || it->second.actual_emote()) {++it;continue;}
                const auto id=it->first;
                const auto before=it->second;
                if (before.actual_group()) for (const auto& view:{before.current(),before.next_readonly()})
                    if (std::none_of(result->exited.begin(),result->exited.end(),[&](const auto& x){return x.same_owner(view);}))
                        result->exited.push_back(view);
                ++it;
                actual_layer_retirements.remove(bindings,id); // EXACT old receiver, not its backlink.
                bindings.emplace(id,ActualLayerBinding(before.bank_aliases(),before.producer(),before.member_key()));
            }
            auto peak=result->metadata_bytes();actual_add(peak,actual_registry_bytes(bindings));
            admit_actual_metadata(peak);
            return result;
        }
        const auto render_id=[&](SceneNodeId id) { return std::find(native_ids.begin(),native_ids.end(),id)!=native_ids.end(); };
        auto& factory=actual_layer_factory();
        result->fresh.reserve(ids.size());result->existing.reserve(ids.size());
        for (const auto id:ids) {
            const auto found=bindings.find(id);
            if (found==bindings.end()) throw std::logic_error("ordinary activation lost its creation record");
            const auto before=found->second;
            if (before.has_actual_owner()) {factory.qualify(before);found->second.set_deep_domain(render_id(id));continue;}
            if (before.producer()==OrdinaryLayerProducer::plain_group) {
                if(membership_recipe && !membership_recipe->count(id))
                    throw std::logic_error("actual slot Group graph is missing its explicit membership recipe");
                auto registration=factory.allocate_group(id,before.current_only());
                registration.set_producer(before.producer(),before.member_key());registration.set_deep_domain(render_id(id));
                credit_actual_owner(registration.binding());
                ActualDomainEdit::NewGroup group;
                group.id=id;group.registration=std::move(registration);
                group.current=before.current();group.next=before.next_readonly();
                result->fresh.push_back(std::move(group));
                bindings.erase(found); // Old legacy copy, same cells still owned by live binding + recipe.
            } else {
                const auto& states=current.contains(id)?layer_interactions:pending_layer_interactions;
                const auto state=states.find(id);
                LayerLeafInteraction input;
                if (state!=states.end()) input={state->second.threshold,
                    state->second.drag_area,state->second.surface_width,state->second.surface_height,state->second.filled_alpha};
                auto registration=factory.isolated_leaf(id,before.current(),before.next_readonly(),input,before.current_only());
                registration.set_producer(before.producer(),before.member_key());registration.set_deep_domain(render_id(id));credit_actual_owner(registration.binding());
                bindings.erase(found);
                factory.bind_candidate(std::move(registration),bindings,buffered_layers()?next_events:current_events,
                    buffered_layers()?ActualLayerPhase::next:ActualLayerPhase::current);
            }
        }
        const auto members=[&](const Scene& scene,SceneNodeId id) {
            LayerGroupOwner::Children values;
            if (scene.contains(id)) for (const auto child:scene.children(id)) {
                const auto fresh=std::find_if(result->fresh.begin(),result->fresh.end(),[&](const auto& x){return x.id==child;});
                std::string key=fresh!=result->fresh.end()?fresh->registration.binding().member_key()
                    : bindings.at(child).member_key();
                if (!values.emplace(std::move(key),result->object(child)).second)
                    throw std::logic_error("ordinary construction has duplicate real member keys");
            }
            return values;
        };
        const auto metadata=[&](SceneNodeId id) {
            const auto& source=current.contains(id)?current:next;
            const auto& node=source.node(id);
            const auto existing=bindings.find(id);
            auto value=existing!=bindings.end() && existing->second.actual_group()
                ?existing->second.actual_group()->metadata():LayerGroupMetadata{};
            if(existing==bindings.end() || !existing->second.actual_group())
                value.charset=static_cast<std::uint32_t>(script_charset);
            value.intermediate_enabled=node.intermediate.enabled;value.intermediate_format=node.intermediate.raw_format;
            if(existing!=bindings.end() && existing->second.actual_group()) {
                const auto before=existing->second.actual_group()->metadata();
                value.current_intermediate=before.current_intermediate;value.next_intermediate=before.next_intermediate;
            } else {
                value.current_intermediate=render_id(id)?completed_actual_warm(current,id):LayerSurfaceAlias{LayerSurfaceAvailability::absent,{},{}};
                value.next_intermediate=render_id(id) && buffered_layers()?completed_actual_warm(next,id):value.current_intermediate;
            }
            return value;
        };
        for (auto& group:result->fresh) {
            group.current_members=members(current,group.id);
            group.next_members=buffered_layers()?members(next,group.id):group.current_members;
            group.shared=membership_recipe?membership_recipe->at(group.id):!buffered_layers();
            if(group.shared && group.current_members!=group.next_members)
                throw std::logic_error("explicit shared membership recipe has unequal actual child/key rosters");
            group.metadata=metadata(group.id);
        }
        for (const auto id:ids) {
            const auto found=bindings.find(id);
            if (found==bindings.end() || !found->second.actual_group()) continue;
            auto first=members(current,id),second=buffered_layers()?members(next,id):first;
            auto group=found->second.actual_group();
            const auto same=!buffered_layers() || (&group->named_children(false)==&group->named_children(true)
                && first==group->named_children(false) && second==group->named_children(true));
            result->existing.push_back({group,group->prepare_bindings(std::move(first),std::move(second),metadata(id),same)});
        }
        if (retired_actual_bindings.size()+result->existing.size()>4096)
            throw std::length_error("actual membership retirement token bound exceeded");
        auto peak=result->metadata_bytes();actual_add(peak,actual_registry_bytes(bindings));
        actual_add(peak,actual_product(4096,sizeof(LayerGroupBindingsEdit)));
        admit_actual_metadata(peak);
        retired_actual_bindings.reserve(retired_actual_bindings.size()+result->existing.size());
        if (retired_actual_bindings.capacity()>4096)
            throw std::length_error("actual membership retirement capacity bound exceeded");
        return result;
    }
    void activate_actual_group_graph(SceneNodeId id,bool native_render=true) {
        if(homing_glyph || active_glyph_homing)
            throw std::logic_error("ordinary Group deep mutation cannot qualify retained homing presentations");
        if (buffered_layers()) {
            std::map<SceneNodeId,const LayerTreeEntry*> current, next;
            for (const auto& row : current_layers.entries()) current.emplace(row.second.id,&row.second);
            for (const auto& row : layers.entries()) next.emplace(row.second.id,&row.second);
            const auto belongs = [&](const auto& entries, SceneNodeId node) {
                while (node != scene_root) {
                    if (node == id) return true;
                    const auto found = entries.find(node);
                    if (found == entries.end()) return false;
                    node = found->second->parent;
                }
                return false;
            };
            for (const auto& row : current) {
                const auto other = next.find(row.first);
                if (other != next.end() && row.second->name != other->second->name
                    && (belongs(current,row.first) || belongs(next,row.first)))
                    throw std::logic_error("actual Group activation during unpublished lyrename is unsupported");
            }
        }
        const auto selected=layer_property_banks.find(id);
        if (selected==layer_property_banks.end() || selected->second.producer()!=OrdinaryLayerProducer::plain_group)
            throw std::logic_error("Group deep mutation requires its recorded ordinary creation producer");
        if (!ordinary_group_graph_supported(id,layer_property_banks,layer_scene,pending_layer_scene,
            native_layer_events,pending_layer_events))
            throw std::logic_error("Group deep mutation rejects mixed/unknown children before any effects");
        admit_actual_metadata(actual_registry_bytes(layer_property_banks));
        auto bindings=layer_property_banks;auto current_events=native_layer_events,next_events=pending_layer_events;
        auto domain=prepare_actual_domain(bindings,layer_scene,pending_layer_scene,current_events,next_events,id,native_render);
        auto properties=prepare_ordinary_property_publication({}, {},std::move(domain));
        auto events=prepare_event_publication({&current_events,buffered_layers()?&next_events:nullptr});
        precheck_ordinary_property_publication(properties);
        commit_ordinary_property_publication(std::move(properties));commit_event_publication(std::move(events));
        publish_ordinary_bindings(bindings);native_layer_events.swap(current_events);
        if (buffered_layers()) pending_layer_events.swap(next_events);
    }

    void commit_actual_alias_bookkeeping(const void* identity) noexcept {
        for(const auto& binding:layer_property_banks)if(binding.second.actual_identity()==identity) {
            const auto current=binding.second.current(),next=binding.second.next_readonly();
            if(current.valid() && next.valid() && current.same_owner(next))erase_ordinary_fork(binding.first);
        }
    }
    LayerPropertyView publish_actual_group_ordinary_child(
            const std::shared_ptr<LayerOwnedChild>& child) {
        const auto leaf=std::dynamic_pointer_cast<LayerPropertyChild>(child);
        const auto gpu=std::dynamic_pointer_cast<LayerGpuOwner>(child);
        if (!leaf && !gpu)
            throw std::logic_error("Group child NEXT requires its actual registered subtype publisher");
        if (gpu && gpu->renderer()!=rebuild_options.layer_gpu_renderer)
            throw std::logic_error("actual GPU child publisher has a foreign renderer");
        const auto selected=child->property(true);
        if (!selected.valid() || !layer_property_owners->owns(selected))
            throw std::logic_error("actual child NEXT is unavailable or in another generation");
        admit_actual_projection_growth(true,false,1);
        const auto* value=selected.value_readonly();
        if (!value) throw std::logic_error("actual child NEXT value is unavailable");
        if (value->animation_state || !value->group_backlink.expired()
            || (value->node.kind!=SceneNodeKind::image && value->node.kind!=SceneNodeKind::solid))
            throw std::logic_error("ordinary Group child publisher cannot qualify another actual subtype");
        auto current=std::make_unique<ActualProjectedBank>(layer_scene_policy);
        current->scene.copy_from(layer_scene,SceneRenderStateCopy::shared);
        current->events=native_layer_events;
        current->interactions=layer_interactions;
        for (const auto& binding : layer_property_banks) {
            // Object selectors are shared only by the same actual child. Equal
            // property identity in a separate assigned object is insufficient.
            if (binding.second.actual_identity()!=child->identity()
                || !current->scene.contains(binding.first)) continue;
            const auto state=current->interactions.find(binding.first);
            if (state==current->interactions.end() || !value->event_state
                || !current->events.bind(binding.first,value->event_state))
                throw std::logic_error("actual child prefix lacks its Scene/interaction/event binding");
            update_bank_node(current->scene,binding.first,value->node);
            state->second.transform=value->transform;
            state->second.shader=value->shader;
            state->second.color_multiply=static_cast<std::int32_t>(value->color_multiply);
            current->changed=true;
        }
        auto events=prepare_event_publication({&current->events});
        precheck_actual_projection(events);
        const std::vector<ActualProjectionWrite> candidate_values{{selected,value}};
        admit_actual_projection_peak(current.get(),nullptr,candidate_values);
        // Group consumer has already leased this child's CURRENT before entering
        // us. No fallible/foreign calls occur between its actual selector update
        // and the current Scene/event prefix commit.
        auto retired=leaf ? leaf->banks().publish_next() : LayerPropertyView{};
        std::unique_ptr<ActualProjectedBank> no_pending;
        commit_actual_projection(current,no_pending,std::move(events));
        commit_actual_alias_bookkeeping(child->identity());
        return retired;
    }

    std::vector<std::shared_ptr<LayerOwnedChild>> actual_next_child_order(const std::shared_ptr<LayerGroupOwner>& group) const {
        const auto& members=group->named_children(true);
        admit_actual_metadata(actual_product(members.size(),sizeof(std::shared_ptr<LayerOwnedChild>)+sizeof(SceneNodeId)));
        std::vector<std::shared_ptr<LayerOwnedChild>> result;result.reserve(members.size());
        bool found=false;
        for(const auto& binding:layer_property_banks) if(binding.second.actual_group()==group
                && pending_layer_scene.contains(binding.first)) {
            const auto children=pending_layer_scene.children(binding.first);
            if(children.size()!=members.size())throw std::logic_error("actual NEXT membership and placement disagree");
            std::size_t index=0;
            for(const auto id:children) {
                const auto child=layer_property_banks.find(id);
                if(child==layer_property_banks.end() || !child->second.has_actual_owner())
                    throw std::logic_error("actual NEXT placement lacks its original factory child");
                const auto member=members.find(child->second.member_key());
                if(member==members.end() || member->second->identity()!=child->second.actual_identity())
                    throw std::logic_error("actual NEXT named membership is not this SAME placed child");
                if(found) {if(result.at(index)->identity()!=member->second->identity())
                    throw std::logic_error("assigned actual NEXT placements disagree on observed child order");}
                else result.push_back(member->second);
                ++index;
            }
            found=true;
        }
        if(!found)throw std::logic_error("actual NEXT Group has no genuine placement producer");
        return result;
    }
    enum class ActualCurrentProjection { after_parent_publish };
    std::string actual_name(SceneNodeId id,const LayerTree& tree) const {
        for (const auto& entry:tree.entries()) if (entry.second.id==id) return entry.second.name;
        throw std::logic_error("actual placement has no original name-tree producer record");
    }
    std::unique_ptr<ActualProjectedBank> prepare_actual_current_after_parent(
            const std::shared_ptr<LayerGroupOwner>& receiver,ActualCurrentProjection) {
        admit_actual_projection_growth(true,false,layer_property_banks.size());
        auto candidate=std::make_unique<ActualProjectedBank>(layer_scene_policy);
        candidate->scene.copy_from(layer_scene,SceneRenderStateCopy::shared);
        candidate->events=native_layer_events;candidate->interactions=layer_interactions;
        candidate->tree=std::make_unique<LayerTree>(buffered_layers()?current_layers:layers);
        const auto source_checkpoint=pending_layer_scene.export_checkpoint();
        for (const auto& binding:layer_property_banks) {
            if (binding.second.actual_group()!=receiver || !pending_layer_scene.contains(binding.first)) continue;
            const auto id=binding.first,parent=pending_layer_scene.parent(id);
            // A newly created child whose parent has not yet published is not
            // attached early. Its REAL property selector has still advanced;
            // the parent's later consumer will project that exact CURRENT.
            if (parent!=scene_root && !candidate->scene.contains(parent)) continue;
            const auto name=actual_name(id,layers);
            auto names=layers;
            auto retained=names.extract_existing_subtree(name);
            if (!retained) throw std::logic_error("actual parent NEXT lost its name-tree placement");
            std::vector<SceneCheckpointNode> nodes;
            std::vector<SceneNodeId> selected_ids;
            const auto visit=[&](const auto& self,const std::shared_ptr<LayerOwnedChild>& object,
                    std::string path,SceneNodeId parent_id,bool root,std::size_t depth)->void {
                if (depth>layer_scene_policy.max_depth || nodes.size()==Scene::maximum_checkpoint_nodes)
                    throw std::length_error("actual CURRENT topology exceeds its graph bounds");
                const auto placement=layers.lookup(path);
                if (!placement) throw std::logic_error("actual CURRENT child has no explicit factory placement");
                const auto actual=layer_property_banks.find(placement->id);
                if (actual==layer_property_banks.end() || actual->second.actual_identity()!=object->identity())
                    throw std::logic_error("actual CURRENT placement is not bound to that SAME child object");
                actual_factory->qualify(actual->second);
                const auto property=root?receiver->property(true):object->property(false);
                const auto* value=property.value_readonly();
                if (!value || !value->event_state || !layer_property_owners->owns(property))
                    throw std::logic_error("actual CURRENT topology has an unavailable property/event cell");
                const auto source=std::find_if(source_checkpoint.nodes.begin(),source_checkpoint.nodes.end(),
                    [&](const auto& row){return row.id==placement->id;});
                if (source==source_checkpoint.nodes.end())
                    throw std::logic_error("actual CURRENT placement has no owned Scene creation sequence");
                auto node=value->node;
                // Name order belongs to this installation, not to the shared
                // property cell (a false clone starts with constructor z=0).
                node.properties.z=placement->sibling;
                node.properties.sibling_name=placement->sibling_name;
                node.properties.sibling_kind=placement->sibling_kind;
                node.intermediate_allocation=pending_layer_scene.node(placement->id).intermediate_allocation;
                if (const auto group=std::dynamic_pointer_cast<LayerGroupOwner>(object)) {
                    const auto original=value->group_backlink.lock();
                    if (!original || original->renderer()!=actual_renderer)
                        throw std::logic_error("actual CURRENT property has no original Group renderer");
                    const auto mode=original->metadata();
                    node.intermediate.enabled=mode.intermediate_enabled;
                    node.intermediate.raw_format=mode.intermediate_format;
                    nodes.push_back({placement->id,std::move(node),parent_id,source->sequence});
                    selected_ids.push_back(placement->id);
                    // Typed CURRENT-after-parent-publish: a SELF receiver will
                    // select its NEXT membership. A foreign original backlink
                    // remains on CURRENT; publishing the recipient never flips it.
                    const auto pending_members=root && original==receiver;
                    for (const auto& member:original->named_children(pending_members))
                        self(self,member.second,path+"."+member.first,placement->id,false,depth+1);
                } else {
                    if ((!std::dynamic_pointer_cast<LayerPropertyChild>(object)
                         && !std::dynamic_pointer_cast<LayerGpuOwner>(object))
                        || value->animation_state || !value->group_backlink.expired())
                        throw std::logic_error("ordinary CURRENT topology cannot qualify a mixed subtype");
                    nodes.push_back({placement->id,std::move(node),parent_id,source->sequence});
                    selected_ids.push_back(placement->id);
                }
                for(auto& entry:retained->entries) if(entry.id==placement->id) entry.anchor=value->transform.anchor;
            };
            visit(visit,receiver,name,parent,true,0);
            // Foreign-backlink membership may be smaller. A retained-tree row
            // survives only if its own actual factory object was selected above.
            retained->entries.erase(std::remove_if(retained->entries.begin(),retained->entries.end(),
                [&](const auto& entry){return std::find(selected_ids.begin(),selected_ids.end(),entry.id)==selected_ids.end();}),
                retained->entries.end());
            auto erased=candidate->tree->stage_erase(name);
            candidate->events.erase_nodes(erased.removed_ids);
            for (const auto removed:erased.removed_ids) candidate->interactions.erase(removed);
            // Re-bind from REAL CURRENT child/selected NEXT parent cells after
            // removing the previous namespace. No event holder is manufactured.
            for (const auto& row:nodes) {
                const auto& actual=layer_property_banks.at(row.id);
                const auto property=row.id==id?receiver->property(true):actual.current();
                if (!candidate->events.bind(row.id,property.event_state()))
                    throw std::logic_error("actual CURRENT event rebind was refused");
                auto state=pending_layer_interactions.at(row.id);const auto* value=property.value_readonly();
                state.transform=value->transform;state.shader=value->shader;
                state.color_multiply=static_cast<std::int32_t>(value->color_multiply);
                candidate->interactions.emplace(row.id,std::move(state));
            }
            candidate->tree->restore_existing_subtree(*retained);
            const std::vector<SceneNodeId> remove=candidate->scene.contains(id)?std::vector<SceneNodeId>{id}:std::vector<SceneNodeId>{};
            auto edit=candidate->scene.stage_preserved_edit(remove,nodes,source_checkpoint.next_sequence);
            if (!candidate->scene.commit_edit(std::move(edit)))
                throw std::logic_error("actual CURRENT candidate changed during typed preparation");
            for(const auto removed:erased.removed_ids) if(!candidate->scene.contains(removed))
                candidate->removed.push_back(removed);
            candidate->changed=true;
        }
        return candidate;
    }
    void publish_actual_group_next(const std::shared_ptr<LayerGroupOwner>& receiver,
            std::vector<const void*>& published) {
        struct Projection final : ActualGroupProjectionBridge {
            Impl& runtime;std::vector<const void*>& published;
            std::unique_ptr<ActualProjectedBank> current;EventPublication events;
            std::shared_ptr<LayerGroupOwner> parent;
            Projection(Impl& r,std::vector<const void*>& p):runtime(r),published(p) {}
            void prepare_surface(const std::shared_ptr<LayerGroupOwner>&,const LayerGroupSurfaceEdit&) override {
                throw std::logic_error("NEXT topology is not a SetSurface projection");
            }
            void prepare_next(const std::shared_ptr<LayerGroupOwner>& group,const LayerGroupPublication&) override {
                parent=group;
                current=runtime.prepare_actual_current_after_parent(group,ActualCurrentProjection::after_parent_publish);
                events=runtime.prepare_event_publication({&current->events});
                runtime.precheck_actual_projection(events);
                const std::vector<ActualProjectionWrite> writes;
                runtime.admit_actual_projection_peak(current.get(),nullptr,writes);
            }
            void commit_prepared() noexcept override {
                std::unique_ptr<ActualProjectedBank> none;
                runtime.commit_actual_projection(current,none,std::move(events));
                runtime.commit_actual_alias_bookkeeping(parent->identity());
                published.push_back(parent->identity()); // Caller pre-reserved the edge bound.
            }
        } projection(*this,published);
        actual_group_consumers.publish_next(receiver,[&](const auto& child) {
            auto old=publish_actual_group_ordinary_child(child);
            published.push_back(child->identity());return old;
        },&projection,[this](const auto& group){return actual_next_child_order(group);});
    }

LayerPixelEditResult edit_actual_group_receiver(
            const std::shared_ptr<LayerGroupOwner>& receiver,const ScriptTag& tag) {
        if (!receiver || !layer_property_owners->owns(receiver->property(false)))
            throw std::logic_error("actual Group pixel receiver is not in this Runtime generation");
        const auto supplier=receiver->surface(); // CURRENT GetSurface; never NEXT/fork.
        if (supplier.availability==LayerSurfaceAvailability::unsupported)
            throw std::logic_error("actual Group source supplier is outside the admitted source domain");
        auto source=supplier.source_owner;
        if (!source && supplier.image) source=surface_cache().source_for_image(supplier.image);
        LayerPixelEditConsumer consumer;
        consumer.publish_source=[this,receiver](const SurfaceSource& edited) {
            publish_actual_group_surface(receiver,edited);
        };
        consumer.load_blend=[this](const LayerPixelEditRequest& request) {
            const auto key=magic_paths.resolve(script_path_utf8(request.file,request.string_charset));
            if (!key) throw std::invalid_argument("lyedit Blend resource alias is not registered");
            return surface_cache().load_source(*key,layer_image_limits);
        };
        // Null CURRENT supplier reaches the existing precise native absent
        // String. R still owns Prepare/Unload/DeleteCache/access/kernel/Finish.
        return consume_layer_pixel_edit_source(surface_cache(),source,
            LayerPixelEditReceiverKind::ordinary,tag,consumer,layer_image_limits.image,
            layer_pixel_edit_render_limits(layer_image_limits.image));
    }

    struct ActualWarmCapture final : ActualGroupWarmProjection {
        struct Record {
            std::shared_ptr<SceneIntermediateAllocationState> allocation;
            std::shared_ptr<LayerGroupOwner> receiver,render_owner;
            LayerPropertyView property;
            const LayerPropertyValue* value=nullptr;
            bool pending=false;
        };
        std::shared_ptr<LayerPropertyOwners> authority;
        std::vector<Record> records;
        ActualGroupWarmRoute resolve(const ScenePreparedSurfaceOutput& output) const override {
            ActualGroupWarmRoute route;
            for (const auto& record:records) if (record.allocation==output.owner) {
                if (!authority->owns(record.property) || record.property.value_readonly()!=record.value)
                    throw std::logic_error("actual output projection changed its property generation/value");
                if (route.render_owner && (route.render_owner!=record.render_owner
                    || route.current!=!record.pending || route.next!=record.pending))
                    throw std::logic_error("one actual output allocation has conflicting Group owners or phases");
                // A property fork may retain the same original Group backlink.
                // Validate every alias; the first placement cannot hide a foreign
                // render owner or a changed property generation/value.
                route={record.render_owner,!record.pending,record.pending};
            }
            return route; // Explicit unrelated output remains unmirrored.
        }
        bool current() const noexcept override {
            for (const auto& record:records)
                if (!authority->owns(record.property) || record.property.value_readonly()!=record.value) return false;
            return true;
        }
        std::size_t declared_metadata_bytes() const override {
            return sizeof(*this)+actual_product(records.capacity(),sizeof(Record));
        }
    };
    std::shared_ptr<const ActualWarmCapture> capture_actual_render_projection(const Scene& scene,bool pending) const {
        admit_actual_metadata(sizeof(ActualWarmCapture)
            +actual_product(layer_property_banks.size(),sizeof(ActualWarmCapture::Record)));
        auto result=std::make_shared<ActualWarmCapture>();result->authority=layer_property_owners;
        result->records.reserve(layer_property_banks.size());
        const auto& events=pending?pending_layer_events:native_layer_events;
        for (const auto& binding:layer_property_banks) {
            if (!binding.second.deep_domain() || !scene.contains(binding.first)) continue;
            const auto receiver=binding.second.actual_group();
            if (!receiver) continue;
            actual_factory->qualify_event(binding.first,binding.second,events,
                pending?ActualLayerPhase::next:ActualLayerPhase::current);
            const auto property=pending?binding.second.next_readonly():binding.second.current();
            const auto* value=property.value_readonly();
            const auto render=value?value->group_backlink.lock():nullptr;
            const auto node=scene.node(binding.first);
            if(!node.intermediate.enabled) continue;
            if (!render || render->renderer()!=actual_renderer || !node.intermediate_allocation)
                throw std::logic_error("actual Group projection lacks its original renderer/allocation record");
            result->records.push_back({node.intermediate_allocation,receiver,render,property,value,pending});
        }
        admit_actual_metadata(result->declared_metadata_bytes());
        return result;
    }
    DrawList flatten_actual_frame(const Scene& scene,unsigned width,unsigned height,Color clear,
            const SceneContent& content,const std::vector<DrawQuad>& overlay,bool pending,
            const SceneAttachments& attachments,SceneRasterCache* cache) const {
        if (retired_actual_warm.size()==4096)
            throw std::length_error("actual output retirement call bound exceeded");
        admit_actual_metadata(actual_product(4096,sizeof(std::unique_ptr<ActualGroupWarmOutputs>)));
        retired_actual_warm.reserve(retired_actual_warm.size()+1);
        if (retired_actual_warm.capacity()>4096)
            throw std::length_error("actual output retirement capacity bound exceeded");
        auto projection=capture_actual_render_projection(scene,pending);
        const auto helper_bytes=sizeof(ActualGroupWarmOutputs)+projection->declared_metadata_bytes();
        admit_actual_metadata(helper_bytes);
        auto publication=std::make_unique<ActualGroupWarmOutputs>(actual_renderer,std::move(projection),
            [this,helper_bytes](std::size_t bytes){auto combined=helper_bytes;actual_add(combined,bytes);admit_actual_metadata(combined);});
        // The owning helper/vector are admitted before Scene calls its producer.
        auto frame=actual_renderer->flatten(scene,width,height,clear,content,overlay,attachments,cache,publication.get());
        retired_actual_warm.push_back(std::move(publication));
        return frame;
    }

    void configure_layer_event(const ScriptTag& tag, const Scene& scene, LayerEventRegistry& registry,
                               const LayerTree& tree,
                               const LayerInteractionStates& states,
                               std::optional<LayerTreeEntry> target = {}) {
        auto& native_layer_events = registry;
        const auto& layers = tree;
        const auto name = tag.parameters.find("id");
        if (name == tag.parameters.end()) return;
        const auto layer = target ? target : layers.lookup(name->second);
        if (!layer) return;
        const auto type_field = tag.parameters.find("type"), mode_field = tag.parameters.find("mode");
        if (type_field == tag.parameters.end() || mode_field == tag.parameters.end()) return;
        const auto type = parse_layer_event_type(type_field->second);
        const auto mode = parse_layer_event_mode(mode_field->second);
        if (!type || !mode) return;
        // An existing overlay already belongs to the outer unpublished
        // command. Live registries still need their own isolated overlay.
        std::optional<LayerEventRegistry> isolated;
        if (!registry.staged()) isolated.emplace(native_layer_events);
        auto& staged=isolated ? *isolated : native_layer_events;
        if (layer->kind == LayerTreeKind::group && (*mode == LayerEventMode::enable || *mode == LayerEventMode::disable)) {
            auto pending=layers.children(layer->id);
            while (!pending.empty()) {
                const auto child=pending.back(); pending.pop_back();
                if (child.kind==LayerTreeKind::wrapped)
                    staged.set_mode(child.id,*type,*mode==LayerEventMode::enable);
                else {
                    const auto descendants=layers.children(child.id);
                    pending.insert(pending.end(),descendants.begin(),descendants.end());
                }
            }
        } else {
            LayerEventWriteContext context;
            context.enable_after_listener_write = layer->kind == LayerTreeKind::wrapped;
            context.visible = native_layer_visible(layer->id, &scene);
            if ((*mode == LayerEventMode::init || *mode == LayerEventMode::reset)
                && staged.needs_rollout_seed(layer->id, *type, context.visible))
                context.current_hit = native_layer_hit(layer->id, nullptr, nullptr, &scene, &states);
            staged.apply(layer->id, tag, context);
        }
        auto publication = registry.staged() ? EventPublication{} : prepare_event_publication({&staged});
        commit_event_publication(std::move(publication));
        if (isolated) native_layer_events.swap(*isolated);
    }
    bool edit_ordinary_event_cells(const ScriptTag& tag) {
        const auto id=tag.parameters.find("id"), type_field=tag.parameters.find("type"), mode_field=tag.parameters.find("mode");
        if (id==tag.parameters.end() || type_field==tag.parameters.end() || mode_field==tag.parameters.end()) return false;
        const auto target=layers.lookup(id->second);
        const auto type=parse_layer_event_type(type_field->second);
        const auto mode=parse_layer_event_mode(mode_field->second);
        if (!target || !type || !mode || homing_glyph) return false;
        // Only a first, non-draggable rollout listener needs a hit seed. Use
        // visible=true conservatively: an empty hidden receiver still takes
        // the full path. Both banks must be free of sampling before bypassing
        // geometry preparation; they can have different listener sets.
        if (*type==LayerEventType::rollout && (*mode==LayerEventMode::init || *mode==LayerEventMode::reset)) {
            if (layer_scene.contains(target->id)
                && native_layer_events.needs_rollout_seed(target->id,*type,true)) return false;
            if (buffered_layers() && pending_layer_scene.contains(target->id)
                && pending_layer_events.needs_rollout_seed(target->id,*type,true)) return false;
        }
        const auto key = ordinary_event_key();
        const bool reuse=ordinary_event_qualification.matches(key);
        const bool live_external=reuse && ordinary_event_qualification.external_count;
        if ((!reuse || ordinary_event_qualification.has_actual_group)
            && !actual_groups_match_live(layer_scene,pending_layer_scene,native_layer_events,pending_layer_events))
            return false;
        bool reusable_raw_projection = true;
        const auto projected=[&](const Scene& scene,const LayerEventRegistry& events,bool pending) {
            bool matches=true;
            const auto check=[&](const auto& binding,const SceneNode& node) {
                if (!matches || binding.second.producer()==OrdinaryLayerProducer::coordinator) return;
                const auto id=binding.first;
                binding.second.inspect_selected_property(pending,[&](const LayerPropertyView& owner) {
                    const auto* value=owner.value_readonly();
                    matches=value && layer_property_owners->owns(owner) && events.holder_identity(id)==value->event_state.get()
                        && node.matrix_cache==value->node.matrix_cache && node.ordinary_cache==value->node.ordinary_cache
                        && node.ordinary_mask_transition==value->node.ordinary_mask_transition;
                    if (matches && !binding.second.has_actual_owner() && value->emote_surface
                        && !value->emote_output_published && value->node.kind!=SceneNodeKind::emote_pending)
                        reusable_raw_projection=false;
                });
            };
            if (!reuse) visit_bound_scene_nodes(scene,layer_property_banks,check);
            else {
                for (std::size_t i=0;i<ordinary_event_qualification.external_count;++i) {
                    const auto id=ordinary_event_qualification.external[i];
                    const auto binding=layer_property_banks.find(id);
                    if (binding==layer_property_banks.end() || !binding->second.has_actual_owner()) return false;
                    if (scene.contains(id)) check(*binding,scene.node_readonly(id));
                }
            }
            return matches;
        };
        if (!reuse || live_external) {
            if (!projected(layer_scene,native_layer_events,false)
                || (buffered_layers() && !projected(pending_layer_scene,pending_layer_events,true))) {
                ordinary_event_qualification.clear();return false;
            }
        }
        if (!reuse) {
            ordinary_event_qualification.remember(key,!buffered_layers());
            if (ordinary_event_qualification.valid) {
                auto& receipt=ordinary_event_qualification;
                for (const auto& binding:layer_property_banks) {
                    if (!layer_scene.contains(binding.first) && !pending_layer_scene.contains(binding.first))
                        reusable_raw_projection=false;
                    if (binding.second.has_actual_owner()) {
                        if (receipt.external_count==receipt.external.size()) { receipt.clear();break; }
                        receipt.external[receipt.external_count++] = binding.first;
                        receipt.has_actual_group = receipt.has_actual_group || bool(binding.second.actual_group());
                    }
                }
                receipt.reusable_raw_projection=receipt.valid && reusable_raw_projection && !receipt.has_actual_group;
            }
        }
        const bool legacy=ordinary_event_qualification.valid && !ordinary_event_qualification.external_count;
        if (target->kind==LayerTreeKind::group) {
            // Prove the skipped refresh would write identical node values and
            // rebind the same event cells. A changed live input view falls back.
            if (buffered_layers() && !(reuse && legacy && ordinary_event_qualification.unforked_refresh)) {
                bool unchanged=true;
                pending_layer_scene.visit_owned_nodes([&](SceneNodeId id,const SceneNode& node) {
                    if (!unchanged || !layer_scene.contains(id)) return;
                    const auto binding=layer_property_banks.find(id);
                    const bool distinct=binding==layer_property_banks.end()
                        ?forked_layer_states.count(id)!=0:binding->second.distinct();
                    if (distinct) return;
                    const auto& current=layer_scene.node_readonly(id);
                    unchanged=detail::same_scene_refreshed_node_state(current,node)
                        && pending_layer_events.holder_identity(id)==native_layer_events.holder_identity(id);
                });
                if (!unchanged) { ordinary_event_qualification.clear();return false; }
                if (legacy) ordinary_event_qualification.unforked_refresh=true;
            }
            // Retained pixels, masks, shader metadata, hidden nodes and all
            // aggregate limits are still checked before listener preparation.
            (buffered_layers()?pending_layer_scene:layer_scene).validate_retained_metadata();
        }
        // These event writes change only the existing holders. Readonly NEXT
        // queries and drawing already select CURRENT for unforked properties;
        // the next geometry edit/flip refreshes its materialized Scene. No
        // scalar/Scene/membership candidate or new property owner is needed.
        const auto remaining = remaining_event_publication_budget();
        const bool single = target->kind == LayerTreeKind::wrapped &&
            native_layer_events.can_stage_publication_subset(buffered_layers() ? &pending_layer_events : nullptr, remaining);
        const bool has_current = !buffered_layers() || layer_scene.contains(target->id);
        auto current = single ? native_layer_events.stage_publication_subset(has_current ? target->id : scene_root)
                              : LayerEventRegistry(native_layer_events);
        if (buffered_layers()) {
            auto next = single ? pending_layer_events.stage_publication_subset(target->id)
                               : LayerEventRegistry(pending_layer_events);
            configure_layer_event(tag,pending_layer_scene,next,layers,pending_layer_interactions);
            if (has_current)
                configure_layer_event(tag,layer_scene,current,current_layers,layer_interactions,target);
            auto properties=prepare_ordinary_property_publication({});
            auto events=prepare_event_publication({&current,&next});
            precheck_ordinary_property_publication(properties);
            commit_ordinary_property_publication(std::move(properties));
            commit_event_publication(std::move(events));
            if (!single) pending_layer_events.swap(next);
        } else {
            configure_layer_event(tag,layer_scene,current,layers,layer_interactions);
            auto properties=prepare_ordinary_property_publication({});
            auto events=prepare_event_publication({&current});
            precheck_ordinary_property_publication(properties);
            commit_ordinary_property_publication(std::move(properties));
            commit_event_publication(std::move(events));
        }
        if (!single) native_layer_events.swap(current);
        return true;
    }
    static float drag_area_number(std::string_view text) {
        const auto nul = text.find('\0');
        if (nul != text.npos) throw std::invalid_argument("NUL dragarea parsing is outside the supported scope");
        while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r'
            || text.front() == '\n' || text.front() == '\f' || text.front() == '\v')) text.remove_prefix(1);
        if (!text.empty() && text.front() == '+') text.remove_prefix(1);
        double value = 0;
        const auto parsed = parse_decimal_chars(text.data(), text.data() + text.size(), value);
        if (parsed.ec == std::errc::invalid_argument) return 0;
        const auto rounded = static_cast<float>(value);
        if (parsed.ec != std::errc{} || !std::isfinite(rounded) || std::abs(rounded) > 1e6)
            throw std::out_of_range("dragarea requires bounded finite decimal endpoints");
        return rounded;
    }
    static float validated_layer_fade_alpha(std::string_view text) {
        // Called only after the ordinary Lyprop parser accepted its bounded
        // decimal. Native saved alpha divides the atof double, then narrows;
        // it is not the separately rounded display opacity.
        if (!text.empty() && text.front()=='+') text.remove_prefix(1);
        double value=0;const auto parsed=parse_decimal_chars(text.data(),text.data()+text.size(),value);
        if(parsed.ec!=std::errc{} || parsed.ptr!=text.data()+text.size() || !std::isfinite(value)
            || std::abs(value)>1000000)
            throw std::invalid_argument("invalid validated layer restore alpha");
        return static_cast<float>(value/255.0);
    }
    static void parse_drag_area(std::string_view text, LayerInteraction& interaction) {
        if (text.find('\\') != text.npos || text.find('\0') != text.npos)
            throw std::invalid_argument("escaped or NUL dragarea is outside the supported scope");
        if (std::count(text.begin(), text.end(), ',') != 3) return;
        std::array<float, 4> area{};
        for (unsigned i = 0; i < 4; ++i) {
            const auto comma = text.find(',');
            area[i] = drag_area_number(text.substr(0, comma));
            if (comma != text.npos) text.remove_prefix(comma + 1);
        }
        if (area[0] > area[2] || area[1] > area[3])
            throw std::invalid_argument("reversed dragarea endpoints are outside the supported scope");
        interaction.drag_area = area;
    }
    static void require_runtime_effect_source(SceneNode& node) {
        if (node.kind != SceneNodeKind::solid || (!node.style.negative && !node.style.grayscale)) return;
        if (!command_log_and_return)
            throw std::logic_error("negative/grayscale on a Runtime solid has unsupported color-source provenance");
        // Put the solid's RGB into a physical source texel so both renderers
        // apply source effects before ColorMultiply, exactly as for images.
        RgbaImage source; source.width = source.height = 1;
        source.pixels = {static_cast<std::uint8_t>(std::lround(node.properties.tint.r * 255)),
                         static_cast<std::uint8_t>(std::lround(node.properties.tint.g * 255)),
                         static_cast<std::uint8_t>(std::lround(node.properties.tint.b * 255)), 255};
        node.image = seal_immutable_rgba(std::make_shared<const RgbaImage>(std::move(source)));
        node.kind = SceneNodeKind::image;
        node.properties.tint.r = node.properties.tint.g = node.properties.tint.b = 1;
    }
    using BowsTextEnvelopes = std::map<SceneNodeId, std::shared_ptr<const SceneLogicalEnvelope>>;

    // Every caller owns an unpublished Scene candidate. A guaranteed setter
    // can edit that candidate directly; the outer command still validates and
    // publishes all banks together. Keep the nested candidate for id-only or
    // ignored fields, whose temporary envelope refresh must remain discarded.
    void configure_layer_candidate_properties(const ScriptTag& tag, Scene& scene, LayerEventRegistry& registry,
                                    LayerTree& tree, LayerInteractionStates& states,
                                    const OrdinaryMaskLoadResult* mask_update = nullptr,
                                    bool local_frame = false, BowsTextEnvelopes* bows_text = nullptr) {
        const auto has_setter=std::any_of(tag.parameters.begin(),tag.parameters.end(),[](const auto& field) {
            return layer_transform_field(field.first) || field.first=="alpha" || field.first=="visible"
                || field.first=="draggable" || field.first=="dragarea" || field.first=="clickablethreshold"
                || field.first=="clip" || field.first=="colormultiply" || field.first=="layermode"
                || field.first=="negative" || field.first=="grayscale" || field.first=="intermediate_render";
        });
        std::unique_ptr<Scene> staged_scene;
        if (!has_setter) {
            staged_scene=std::make_unique<Scene>(layer_scene_policy);
            staged_scene->copy_from(scene,SceneRenderStateCopy::isolated_targets);
        }
        auto& layer_scene = staged_scene ? *staged_scene : scene;
        if (!local_frame) populate_scene_envelopes(layer_scene, states, anime, anime_images, false, bows_text);
        auto& native_layer_events = registry;
        auto& layers = tree;
        auto& layer_interactions = states;
        const auto name = tag.parameters.find("id");
        if (name == tag.parameters.end()) throw std::invalid_argument("lyprop requires id");
        const auto layer = layers.lookup(name->second);
        if (!layer) throw std::invalid_argument("lyprop requires an existing layer");
        std::optional<OrdinaryMaskLoadResult> prepared_mask;
        const auto mask_name = tag.parameters.find("intermediate_render_mask");
        if (mask_name != tag.parameters.end() && !mask_update) {
            prepared_mask.emplace(layer_mask(mask_name->second,tag.string_charset));
            mask_update = &*prepared_mask;
        }
        auto ordinary = tag;
        ordinary.parameters.erase("intermediate_render_mask");
        // The enclosing command owns the complete interaction snapshot. This
        // helper changes one existing identity, so retain only that value across
        // shader/resource preparation; no live entry is borrowed across IO.
        auto interaction = layer_interactions.at(layer->id);
        const auto shader_update = layer_shaders.prepare_properties(tag, interaction.shader.read(),
            shader_texture_reader(tree, scene, tag.string_charset, local_frame));
        const bool shader_changed = !shader_update.consumed_fields.empty();
        if (shader_changed) {
            interaction.shader = shader_update.binding;
            for (const auto& field : shader_update.consumed_fields)
                if (!layer_transform_field(field) && field != "alpha" && field != "visible"
                    && field != "colormultiply" && field != "layermode" && field != "clip" && field != "intermediate_render"
                    && field != "draggable" && field != "dragarea" && field != "clickablethreshold"
                    && field != "id") ordinary.parameters.erase(field);
        }
        // The enclosing command already owns a private staging registry.
        // Reuse that overlay; a live/fresh registry still needs its own isolated
        // event preparation and the original inner publication boundary.
        std::optional<LayerEventRegistry> isolated_events;
        if (!registry.staged()) isolated_events.emplace(native_layer_events);
        auto& events=isolated_events?*isolated_events:native_layer_events;
        bool transform_changed = false;
        for (auto field = ordinary.parameters.begin(); field != ordinary.parameters.end();) {
            if (event_routing_field(ordinary, field->first)) { ++field; continue; }
            const bool ignored = layer_ignored_creation_field(field->first);
            const bool transform = layer_transform_field(field->first);
            if (layer->kind != LayerTreeKind::wrapped) {
                if (ignored && !native_command_returns())
                    throw std::logic_error("group properties require unsupported native buffer consumers");
            }
            if (ignored || transform) {
                transform_changed = transform_changed || transform;
                field = ordinary.parameters.erase(field);
            } else ++field;
        }
        if (transform_changed) {
            interaction.transform = prepare_layer_transform(tag, interaction.transform);
            layers.set_anchor(layer->id, interaction.transform.anchor);
        }
        bool interaction_changed = false;
        if (native_command_returns() && layer->kind != LayerTreeKind::wrapped) {
            ordinary.parameters.erase("draggable");
            ordinary.parameters.erase("dragarea");
            ordinary.parameters.erase("clickablethreshold");
        }
        const auto threshold = ordinary.parameters.find("clickablethreshold");
        if (threshold != ordinary.parameters.end()) {
            interaction.threshold = static_cast<std::uint32_t>(lifecycle_int32_prefix(threshold->second));
            ordinary.parameters.erase(threshold); interaction_changed = true;
        }
        const auto draggable = ordinary.parameters.find("draggable");
        if (draggable != ordinary.parameters.end()) {
            events.set_draggable(layer->id, draggable->second != "0");
            ordinary.parameters.erase(draggable); interaction_changed = true;
        }
        const auto dragarea = ordinary.parameters.find("dragarea");
        if (dragarea != ordinary.parameters.end()) {
            parse_drag_area(dragarea->second, interaction);
            ordinary.parameters.erase(dragarea); interaction_changed = true;
        }
        if (interaction_changed && layer->kind != LayerTreeKind::wrapped)
            throw std::logic_error("group interaction properties require unsupported native buffer consumers");
        const bool ordinary_changed = std::any_of(ordinary.parameters.begin(), ordinary.parameters.end(),
            [&](const auto& field) { return field.first != "id" && !event_routing_field(ordinary, field.first); });
        auto node = layer_scene.node(layer->id);
        const bool was_visible = node.properties.visible;
        if (ordinary_changed) {
            LayerCommands properties(layer_scene, {}, {}, true);
            properties.bind(layer->name, layer->id);
            node = properties.prepare(ordinary);
            if (ordinary.parameters.count("alpha")) interaction.fade_alpha = validated_layer_fade_alpha(ordinary.parameters.at("alpha"));
            if (ordinary.parameters.count("colormultiply")) {
                const auto color = node.properties.tint;
                interaction.color_multiply = static_cast<std::int32_t>(
                    (std::lround(color.r * 255) << 16) | (std::lround(color.g * 255) << 8)
                    | std::lround(color.b * 255));
            }
        }
        require_runtime_effect_source(node);
        if (transform_changed) assign_layer_transform(node,interaction.transform);
        if (shader_changed) node.shader = !interaction.shader.read().shader.empty()
                && layer_shaders.find(interaction.shader.read().shader)
            ? layer_shaders.prepare_retained_draw(interaction.shader.read()) : nullptr;
        if (!local_frame && video_layers.count(layer->id))
            node.logical_envelope = logical_surface_envelope(SceneLogicalEnvelopeKind::video_selected_ilayer,
                video_logical_dimensions(node, interaction));
        // Revisibility reseeds from the candidate geometry and threshold before publication.
        if (events.needs_visibility_seed(layer->id, was_visible, node.properties.visible))
            events.visibility_changed(layer->id, was_visible, node.properties.visible,
                native_layer_hit(layer->id, &node, &interaction, &layer_scene, &states,local_frame));
        if (mask_update) {
            // Mask resource/admission and other properties publish together.
            // Current/next consume the same owner but check leaf dimensions
            // against each real foreground independently.
            Scene prepared(layer_scene_policy);
            prepared.copy_from(layer_scene);
            if (ordinary_changed || transform_changed || shader_changed)
                prepared.update(layer->id, std::move(node));
            apply_layer_mask(prepared, *layer, *mask_update);
            layer_scene.swap(prepared);
        } else if (ordinary_changed || transform_changed || shader_changed)
            layer_scene.update(layer->id, std::move(node));
        if (interaction_changed || ordinary_changed || transform_changed || shader_changed || mask_update) {
            auto publication = registry.staged() ? EventPublication{} : prepare_event_publication({&events});
            // Resolve after all fallible/foreign preparation. The serial commit
            // cannot insert or erase interaction identities or invoke callbacks.
            auto& selected=layer_interactions.at(layer->id);
            static_assert(std::is_nothrow_swappable_v<LayerInteraction>);
            commit_event_publication(std::move(publication));
            if (staged_scene) scene.swap(*staged_scene);
            std::swap(selected,interaction);
            if (isolated_events) native_layer_events.swap(*isolated_events);
        }
    }
    static std::shared_ptr<const SceneLogicalEnvelope> ui_content_envelope(const std::vector<DrawQuad>& quads) {
        auto envelope = std::make_shared<SceneLogicalEnvelope>();
        envelope->kind = SceneLogicalEnvelopeKind::ui_content;
        for (const auto& quad : quads)
            envelope->objects.push_back({UINT32_MAX,
                compose_affine(quad.transform, {1,0,0,1,quad.bounds.x,quad.bounds.y}),
                quad.bounds.width, quad.bounds.height, true});
        return envelope;
    }
    InputSnapshot ui_input() const {
        auto input = pointer_input();
        input.keys[1] = {effective_key(1, KeyQuery::push), effective_key(1, KeyQuery::down),
                         effective_key(1, KeyQuery::down_edge), effective_key(1, KeyQuery::up_edge),
                         effective_key(1, KeyQuery::decide)};
        return input;
    }
    Affine2D ui_stage_transform(SceneNodeId id) const {
        auto transform = layer_scene.node(id).properties.transform;
        for (auto node = id; node != scene_root; node = layer_scene.parent(node)) {
            if (layer_scene.node(node).properties.clip)
                throw std::logic_error("UI input through an ancestor frame clip is unsupported");
            const auto parent = layer_scene.parent(node);
            if (parent != scene_root)
                transform = compose_affine(layer_scene.node(parent).properties.transform, transform);
        }
        return transform;
    }
    void consume_slider(const ScriptTag& tag) {
        require_input_owner();
        if (editing_layer_state || loading_asb_program || debug_skip_target)
            throw std::logic_error("slider during layer preparation/loading/debug-skip is unsupported");
        struct Guard { bool& active; explicit Guard(bool& value) : active(value) { active = true; }
            ~Guard() { active = false; } } guard(editing_layer_state);
        const auto parameters = parse_slider_parameters(tag);
        auto main = variables.export_main();
        auto staged_variables = variables;
        const auto existing = main.entries.find(parameters.variable);
        std::int32_t initial = 0;
        if (existing == main.entries.end()) staged_variables.set(parameters.variable, initial, VariableTarget::main);
        else if (const auto value = std::get_if<std::int32_t>(&existing->second)) initial = *value;
        else initial = detail::variant_string_integer(std::get<std::string>(existing->second));
        auto prepared = prepare_slider(tag, layer_reader(tag.string_charset), initial, layer_property_owners);
        if (!prepared) throw std::invalid_argument("slider image resource was not found in explicit mounts");
        auto owner = std::make_shared<UiSlider>(std::move(*prepared));
        auto retained = sliders;
        auto bindings = layer_property_banks;
        auto tree = layers;
        auto events = buffered_layers() ? pending_layer_events : native_layer_events;
        auto states = buffered_layers() ? pending_layer_interactions : layer_interactions;
        Scene scene(layer_scene_policy);
        scene.copy_from(buffered_layers() ? pending_layer_scene : layer_scene);
        if (buffered_layers()) refresh_unforked_layers(scene, events, states, tree);
        PreparedLyc wrapper; wrapper.name = parameters.id;
        wrapper.node.logical_envelope = ui_content_envelope(owner->draw_quads());
        SceneNodeId installed = scene_root;
        std::vector<SceneNodeId> retired;
        if (!install_prepared_layer(tag, std::move(wrapper), scene, events, tree, states,
                                    &installed, &retired, false, &bindings)) return;
        retained.emplace(installed, owner);
        SceneContent content;
        for (const auto& slider : retained) if (scene.contains(slider.first))
            content.emplace(slider.first, slider.second->draw_quads());
        const auto renderer = std::dynamic_pointer_cast<SceneIntermediateRenderer>(rebuild_options.layer_gpu_renderer);
        auto* const retain = (buffered_layers() ? next_raster_cache : current_raster_cache).get();
        scene.preflight(1, 1, {0,0,0,0}, content, {}, {}, retain, renderer);
        std::vector<LayerPropertyView> retired_properties;
        prune_ordinary_property_bindings(bindings,buffered_layers() ? layer_scene : scene,
                                        scene,retired_properties);
        auto domain=prepare_actual_domain(bindings,buffered_layers()?layer_scene:scene,scene,
            buffered_layers()?native_layer_events:events,events);
        auto property_publication=prepare_ordinary_property_publication({},std::move(retired_properties),std::move(domain));
        auto event_publication = prepare_event_publication({&events});
        precheck_ordinary_property_publication(property_publication);
        commit_ordinary_property_publication(std::move(property_publication));
        commit_event_publication(std::move(event_publication));
        if (buffered_layers()) {
            pending_layer_scene.swap(scene); pending_layer_events.swap(events);
            pending_layer_interactions.swap(states); layer_publication_pending = true;
        } else {
            layer_scene.swap(scene); native_layer_events.swap(events); layer_interactions.swap(states);
        }
        layers.swap(tree); sliders.swap(retained); publish_ordinary_bindings(bindings);
        variables = std::move(staged_variables);
        if (!buffered_layers()) layer_input.erase_nodes(retired);
        collect_message_roots();
    }
    void consume_slider_stage(SceneNodeId id) {
            const auto found = sliders.find(id);
            if (found == sliders.end() || !layer_scene.contains(id)) return;
            const auto owner = found->second;
            const bool enabled = bool(layer_call_alpha(layer_scene, layer_interactions, id, false));
            auto staged = *owner;
            const auto change = staged.stage_execute(ui_input(), enabled ? ui_stage_transform(id) : Affine2D{}, enabled);
            std::optional<VariableStore> next;
            if (change) {
                next.emplace(variables);
                next->set(change->variable, change->value, VariableTarget::main);
            }
            // Real shared child properties stay unchanged until the matching
            // variable candidate is admissible. The token retains replaced child
            // values through the existing owner publication/notification point.
            if (!staged.can_commit_controller_change())
                throw std::logic_error("slider controller candidate became stale");
            if (!staged.commit_controller_change())
                throw std::logic_error("slider controller publication became stale");
            if (next) variables = std::move(*next);
            *owner = std::move(staged);
            if (change) notify_slider_callback(id, change->value);
    }
    SceneNodeId require_slider_callback_target(std::string_view name) const {
        const auto layer = layers.lookup(name);
        if (!layer || !sliders.count(layer->id))
            throw std::invalid_argument("slider callback requires an actual owned slider");
        return layer->id;
    }
    // Explicit Bridge API. Native CommandSlider still uses its typed variable
    // callback; no guessed onslide script field or official method is added.
    static int set_slider_callback(lua_State* state) {
        auto& self = context(state);
        self.require_input_owner();
        if (lua_gettop(state) != 2 || lua_type(state, 1) != LUA_TSTRING
            || (lua_type(state, 2) != LUA_TFUNCTION && lua_type(state, 2) != LUA_TNIL))
            throw std::invalid_argument("setSliderCallback requires slider id and function or nil");
        const auto id = self.require_slider_callback_target(string_arg(state, 1));
        lua_pushvalue(state, 2);
        const int replacement = self.retain_lua_reference(state);
        int previous = LUA_NOREF;
        try {
            // A Lua allocation may run GC. Resolve the owner again before the
            // C++ registry publication, never retain an iterator across Lua.
            if (!self.sliders.count(id)) {
                self.release_lua_reference(state, replacement); return 0;
            }
            const auto inserted = self.slider_callbacks.try_emplace(id, LUA_NOREF);
            previous = std::exchange(inserted.first->second, replacement);
            if (replacement == LUA_REFNIL) self.slider_callbacks.erase(inserted.first);
        } catch (...) {
            self.release_lua_reference(state, replacement); throw;
        }
        self.release_lua_reference(state, previous);
        return 0;
    }
    static int slider_callback_operation(lua_State* state) {
        auto& self = context(state);
        // Only borrowed references and scalar locals span Lua's possible longjmp.
        lua_rawgeti(state, LUA_REGISTRYINDEX, self.slider_callback_frames.back().reference);
        lua_pushinteger(state, self.slider_callback_frames.back().value);
        lua_call(state, 1, 0);
        return 0;
    }
    void notify_slider_callback(SceneNodeId id, std::int32_t value) {
        const auto found = slider_callbacks.find(id);
        if (found == slider_callbacks.end()) return;
        const auto depth = slider_callback_frames.size();
        if (depth >= 32) throw std::length_error("slider callback nesting exceeds project bound");
        slider_callback_frames.push_back({found->second, value});
        LuaCharsetScope charset_scope(*lua_context,lua_reference_charset(found->second));
        const int base = lua_gettop(lua);
        int status = 0;
        try {
            lua_rawgeti(lua, LUA_REGISTRYINDEX, slider_callback_trampoline);
            status = lua_pcall(lua, 0, 0, 0);
            if (status != 0) {
                const auto error = lua_type(lua, -1) == LUA_TSTRING
                    ? string_arg(lua, -1) : std::string_view("non-string slider callback error");
                record("slider_callback_error", "", error);
                scratch = "[Lua] onslide: " + std::string(error);
            }
            lua_settop(lua, base); slider_callback_frames.resize(depth);
        } catch (...) {
            lua_settop(lua, base); slider_callback_frames.resize(depth); throw;
        }
        if (status != 0) write_host_log(1, scratch);
    }
    void collect_slider_owners() noexcept {
        for (auto it = sliders.begin(); it != sliders.end();) {
            if (!layer_scene.contains(it->first) && (!buffered_layers() || !pending_layer_scene.contains(it->first))
                && (!homing_glyph || !homing_glyph->scene.contains(it->first))) {
                const auto callback = slider_callbacks.find(it->first);
                if (callback != slider_callbacks.end()) {
                    release_lua_reference(lua, callback->second);
                    slider_callbacks.erase(callback);
                }
                it = sliders.erase(it);
            }
            else ++it;
        }
    }
    void consume_layer_stage() {
        // Rev3294 CStage::Execute skips its layer tree while a transition owns the Stage.
        const bool execute_scene = !scene_transition;
        if (touch_release.held && (!touch_timer_live() || script_now <= *touch_release.deadline)) revoke_touch_release();
        auto input = ui_input();
        in_layer_stage = true;
        stage_handler_floor.reset();
        try {
            if (execute_scene) {
                project_actual_backlog_positions();
                refresh_backlog_views();
                const auto text_cohort = capture_text_link_stage();
                if (touch_release.held && !same_touch_targets(text_cohort.order)) {
                    revoke_touch_release();
                    input = ui_input();
                }
                consume_native_layer_stage(text_cohort);
                for (const auto& text : text_cohort.unlayered) consume_text_link_stage(text);
                consume_backlog_overlay_stage();
            }
            // The project geometry event bank is independent of native lyevent.
            const auto produced = layer_input.produce(input);
            for (const auto& item : produced) {
                if (layer_events_suppressed) continue;
                if (!item.repeated && item.type < layer_once.size()) {
                    if (layer_once[item.type]) continue;
                    layer_once[item.type] = true;
                }
                const auto status = static_cast<std::uint32_t>(script.status());
                if (!script.scene_transition_active() && (status == 0 || status == 1 || status == 3 || status == 4))
                    dispatch_mode_event({item.event.name, item.event.parameters, "", 0, false, false,
                                         item.event.string_charset});
                else deferred_layer_events.push(item.event);
            }
        } catch (...) {
            in_layer_stage = false;
            stage_handler_floor.reset();
            layer_once.fill(false);
            throw;
        }
        in_layer_stage = false;
        stage_handler_floor.reset();
        // Native listener type0/1 gates reset after Stage, not at frame start.
        layer_once.fill(false);
        if (execute_scene) retire_animation_consumed_updates();
    }
    void replay_deferred_layers() {
        const auto& batch = deferred_layer_events.begin_replay_lifo();
        std::size_t attempted = 0;
        try {
            for (const auto& item : batch) {
                ++attempted;
                dispatch_mode_event(item);
            }
        } catch (...) {
            // Published effects are not retried; unattempted owning events
            // survive until another actual restore selects replay.
            if (!deferred_layer_events.suspend_replay(attempted)) std::terminate();
            throw;
        }
        deferred_layer_events.finish_replay();
    }
    static int replay_deferred_operation(lua_State* state) {
        context(state).replay_deferred_layers(); return 0;
    }
    PreparedLyc prepare_layer_creation(const ScriptTag& tag, const LayerTree& tree) {
        const auto name = tag.parameters.find("id");
        if (name == tag.parameters.end()) throw std::invalid_argument("lyc requires id");
        (void)LayerPath::parse(name->second, tree.limits());

        const auto mask = tag.parameters.find("mask");
        std::optional<ScriptTag> image_tag;
        if (mask != tag.parameters.end()) {
            (void)validate_tag(tag);
            image_tag.emplace(tag);
            image_tag->parameters.erase("mask");
        }
        auto prepared = prepare_lyc_shared_image(image_tag ? *image_tag : tag,
            layer_reader(tag.string_charset), layer_image_limits.image, debug_skip_target != 0);
        auto& node = prepared.node;
        if (node.image && !prepared.filled_surface)
            node.surface_layer_use = surface_cache().retain_layer_image(node.image);
        if (mask == tag.parameters.end() || debug_skip_target) return prepared;

        // CommandLyc rejects a missing or non-gray source before deleting its
        // old NEXT layer. Bounds or front-format mismatch is a SetMask no-op.
        OrdinaryMaskLoadResult loaded;
        try {
            if (!mask->second.empty()) loaded = layer_mask(mask->second, tag.string_charset, false);
        } catch (const ImageLoadError& error) {
            if (error.stage() != ImageLoadStage::decode
                || (error.code() != ImageLoadErrorCode::malformed_image
                    && error.code() != ImageLoadErrorCode::unsupported_image)) throw;
            throw std::invalid_argument("unsupported image for lyc mask: " + mask->second);
        }
        if (loaded.kind == OrdinaryMaskLoadKind::missing)
            throw std::invalid_argument("lyc mask resource was not found: " + mask->second);
        if (loaded.kind == OrdinaryMaskLoadKind::other_format)
            throw std::invalid_argument("unsupported image format for lyc mask: " + mask->second);
        if (!loaded.mask) throw std::logic_error("gray lyc mask result has no surface");
        if (node.image && (node.surface_format == 1 || node.surface_format == 2)
            && node.image->width == loaded.mask->width && node.image->height == loaded.mask->height)
            node.ordinary_mask = std::move(loaded.mask);
        return prepared;
    }
    bool create_layer(const ScriptTag& tag, Scene& scene, LayerEventRegistry& registry,
                      LayerTree& tree, LayerInteractionStates& states,
                      OrdinaryPropertyBindings* property_bindings=nullptr,
                      std::vector<SceneNodeId>* removed=nullptr,bool retire_input=true,bool additions_only=false,
                      std::optional<OrdinaryEventQualification>* previous_projection=nullptr,
                      std::optional<LayerTree::PlacementEdit>* placement=nullptr,
                      std::optional<PreparedLyc> prepared={},const Scene* creation_source=nullptr,
                      std::optional<SceneEdit>* local_scene=nullptr) {
        if (!prepared) prepared.emplace(prepare_layer_creation(tag,tree));
        if (previous_projection) {
            // Resource providers can reenter the embedding. Capture only
            // after resource preparation, before allocating any new properties.
            if (ordinary_event_qualification.matches(ordinary_event_key()))
                *previous_projection = ordinary_event_qualification;
            ordinary_event_qualification.clear();
        }
        return install_prepared_layer(tag, std::move(*prepared), scene, registry, tree, states,
                                      nullptr,removed,retire_input,property_bindings,{},additions_only,placement,
                                      creation_source,local_scene);
    }
    std::vector<SceneNewNode> prepare_layer_placements(const ScriptTag& tag, PreparedLyc& prepared,
            const LayerTreeChanges& changes, LayerEventRegistry& staged_events,
            LayerInteractionStates& states, OrdinaryPropertyBindings* property_bindings,
            const std::shared_ptr<EmoteSurface>& emote, bool additions_only) {
        std::vector<SceneNewNode> created;
        created.reserve(changes.created.size());
        for (const auto& entry : changes.created) {
            auto node = entry.id == changes.leaf_id ? std::move(prepared.node) : SceneNode{};
            LayerInteraction interaction;
            interaction.transform.anchor = entry.id == changes.leaf_id ? prepared.anchor : Point{};
            if (node.kind == SceneNodeKind::solid) {
                interaction.surface_width = static_cast<unsigned>(node.bounds.width);
                interaction.surface_height = static_cast<unsigned>(node.bounds.height);
                interaction.filled_alpha = static_cast<std::uint8_t>(std::lround(node.properties.tint.a * 255));
            }
            states.emplace(entry.id, interaction);
            node.properties.z = entry.sibling;
            node.properties.sibling_name = entry.sibling_name;
            node.properties.sibling_kind = entry.sibling_kind;
            if (emote && entry.id == changes.leaf_id) {
                auto& factory = actual_layer_factory();
                LayerPropertyValue initial;
                initial.node = std::move(node);
                initial.transform = interaction.transform;
                auto registration = factory.fresh_emote(entry.id, emote, std::move(initial), !buffered_layers());
                registration.set_producer(OrdinaryLayerProducer::emote,
                    entry.name.substr(entry.name.rfind('.') + 1));
                node = registration.binding().current().snapshot().node;
                auto& input = states.at(entry.id);
                input.surface_width = emote->width();
                input.surface_height = emote->height();
                factory.bind_candidate(std::move(registration), *property_bindings, staged_events,
                    buffered_layers() ? ActualLayerPhase::next : ActualLayerPhase::current);
            } else if (property_bindings) {
                if (additions_only && layer_property_banks.count(entry.id))
                    throw std::logic_error("duplicate property identity binding");
                const auto producer=entry.kind==LayerTreeKind::group?OrdinaryLayerProducer::plain_group
                    :tag.name=="lyc" && (node.kind==SceneNodeKind::image || node.kind==SceneNodeKind::solid)
                        ?OrdinaryLayerProducer::image_solid:OrdinaryLayerProducer::coordinator;
                const auto property=create_ordinary_property(*property_bindings,entry.id,node,interaction,
                    staged_events,producer,
                    entry.name.substr(entry.name.rfind('.')==std::string::npos?0:entry.name.rfind('.')+1));
                if (producer!=OrdinaryLayerProducer::coordinator) {
                    // This new node has not entered a Scene. Admit its actual
                    // property's publication cells in the first complete Scene
                    // edit, instead of allocating temporary cells then copying
                    // and validating that Scene again solely to rebind them.
                    const auto& value=*property.value_readonly();
                    node.matrix_cache=value.node.matrix_cache;
                    node.ordinary_cache=value.node.ordinary_cache;
                    node.ordinary_mask_transition=value.node.ordinary_mask_transition;
                }
            } else if (!staged_events.attach(entry.id))
                throw std::runtime_error("layer event identity capacity exceeded");
            created.push_back({entry.id, std::move(node), entry.parent});
        }
        return created;
    }
    // The caller owns unpublished Scene, tree, and interaction candidates.
    // Reuse its staging registry as well, or stage a fresh frame-local registry.
    bool install_prepared_layer(const ScriptTag& tag, PreparedLyc prepared,
            Scene& scene, LayerEventRegistry& registry, LayerTree& tree,
            LayerInteractionStates& states, SceneNodeId* installed = nullptr,
            std::vector<SceneNodeId>* retired = nullptr, bool retire_input = true,
            OrdinaryPropertyBindings* property_bindings = nullptr,
            const std::shared_ptr<EmoteSurface>& emote = {},bool additions_only=false,
            std::optional<LayerTree::PlacementEdit>* placement=nullptr,const Scene* creation_source=nullptr,
            std::optional<SceneEdit>* local_scene=nullptr) {
        auto& layer_scene = scene;
        const auto name = tag.parameters.find("id");
        if (name == tag.parameters.end()) throw std::invalid_argument("layer installation requires id");
        if (placement && additions_only && !emote && !retired && layers.shares_snapshot(tree)) {
            // The resource provider has returned. Plan only on the same NEXT
            // table that the caller observed before its resource preparation.
            auto names = layers.prepare_replacement(name->second, prepared.anchor);
            if (names.result().outcome == LayerTreeReplaceOutcome::blocked_parent) return false;
            if (names.result().changes.removed.empty()) {
                placement->emplace(std::move(names));
                tree = LayerTree(layers.limits()); // Release the candidate's borrowed name table.
            }
        }
        LayerTreeChanges staged_names;
        const bool uses_placement = placement && placement->has_value();
        if (!uses_placement) {
            // Public creation deletes first to adopt the requested leaf key.
            // A direct SetChild replacement retains the existing alias key.
            auto erased = emote || additions_only ? LayerTreeChanges{} : tree.stage_erase(name->second);
            auto replacement = tree.stage_replace_if_reachable(name->second, prepared.anchor);
            // A wrapped strict ancestor can reject SetChild after preparation.
            if (replacement.outcome == LayerTreeReplaceOutcome::blocked_parent) return false;
            staged_names = std::move(replacement.changes);
            if (!emote) {
                staged_names.remove_roots = std::move(erased.remove_roots);
                staged_names.removed = std::move(erased.removed);
                staged_names.removed_ids = std::move(erased.removed_ids);
                staged_names.removed_names = std::move(erased.removed_names);
            }
        }
        const auto& changes = uses_placement ? (*placement)->result().changes : staged_names;
        std::optional<LayerEventRegistry> isolated_events;
        if (!registry.staged()) isolated_events.emplace(registry);
        auto& staged_events = isolated_events ? *isolated_events : registry;
        staged_events.erase_nodes(changes.removed_ids);
        for (const auto id : changes.removed_ids) states.erase(id);
        auto created = prepare_layer_placements(tag, prepared, changes, staged_events, states,
                                                property_bindings, emote, additions_only);
        if (creation_source) {
            if (local_scene && uses_placement)
                *local_scene = creation_source->stage_local_structure(changes.remove_roots, created);
            if (!local_scene || !*local_scene) {
                layer_scene.prepare_bank_replacement(*creation_source,[&](SceneNodeId id) {
                    const auto binding=layer_property_banks.find(id);
                    return binding==layer_property_banks.end() || !binding->second.actual_group();
                },std::move(created),changes.remove_roots);
            }
        } else std::move(layer_scene).edit_unpublished_tree(changes.remove_roots,std::move(created));
        if (isolated_events) registry.swap(*isolated_events);
        if (retire_input && !buffered_layers()) layer_input.erase_nodes(changes.removed_ids);
        if (installed) *installed = changes.leaf_id;
        if (retired) *retired = std::move(staged_names.removed_ids);
        return true;
    }
    void remove_layer_changes(const LayerTreeChanges& changes, Scene& scene, LayerEventRegistry& registry,
                              LayerInteractionStates& states, bool retire_input) {
        if (changes.remove_roots.empty()) return;
        std::move(scene).edit_unpublished_tree(changes.remove_roots,{});
        registry.erase_nodes(changes.removed_ids);
        for (const auto id : changes.removed_ids) states.erase(id);
        if (retire_input && !buffered_layers()) layer_input.erase_nodes(changes.removed_ids);
    }
    const std::string& layer_delete_name(const ScriptTag& tag) const {
        const auto name = tag.parameters.find("id");
        if (name == tag.parameters.end()) throw std::invalid_argument("lydel requires id");
        for (const auto& field : tag.parameters)
            if (field.first != "id" && !event_routing_field(tag, field.first))
                { if (!command_log_and_return) throw std::invalid_argument("unsupported lydel field: " + field.first); }
        return name->second;
    }
    void delete_layer(const ScriptTag& tag, Scene& scene, LayerEventRegistry& registry,
                      LayerTree& tree, LayerInteractionStates& states,
                      std::vector<SceneNodeId>* removed=nullptr,bool retire_input=true) {
        // Both command paths own this unpublished tree, Scene and event bank.
        // On failure they discard the complete edit, including this tree.
        auto changes = tree.stage_erase(layer_delete_name(tag));
        if (changes.remove_roots.empty()) return;
        remove_layer_changes(changes, scene, registry, states, retire_input);
        if (removed) *removed=std::move(changes.removed_ids);
    }
    enum class UnforkedSceneAdmission { validate_projection, validated_copy };
    void refresh_unforked_layers(Scene& scene, LayerEventRegistry& registry,
                                 LayerInteractionStates& states,
                                 const LayerTree& tree) const {
        refresh_unforked_layer_values(scene,registry,states,tree,UnforkedSceneAdmission::validate_projection);
    }
    static bool passive_creation_field(std::string_view key) noexcept {
        // These properties are applied by lyprop. A plain lyc may carry them through unchanged.
        return key == "alpha" || key == "clip" || key == "x" || key == "y" || key == "draggable";
    }
    void copy_and_refresh_unforked_layers(Scene& scene, const Scene& source,
            LayerEventRegistry& registry, LayerInteractionStates& states,const LayerTree& tree,
            const ScriptTag* editing = nullptr,SceneNodeId target = scene_root,std::uint64_t event_stamp=0) const {
        bool simple=editing && sliders.empty() && backlog_roots.empty() && video_layers.empty() && anime_images.empty();
        if (simple && editing->name=="lyprop") {
            for (const auto& field:editing->parameters)
                if (field.first!="id" && field.first!="left" && field.first!="top" && field.first!="clip"
                    && field.first!="alpha" && field.first!="visible" && field.first!="clickablethreshold") simple=false;
            const auto input=states.find(target);
            if (input==states.end() || !input->second.shader.read().shader.empty()
                || (layer_interactions.count(target) && !layer_interactions.at(target).shader.read().shader.empty())) simple=false;
        } else if (simple && editing->name=="lyc") {
            // The copy still precedes resource preparation. Only unique,
            // disabled, unallocated groups can keep their cold target cell.
            const bool fresh_image=target==scene_root && !scene_transition && !homing_glyph;
            for (const auto& f:editing->parameters)
                if (f.first!="id" && f.first!="width" && f.first!="height" && f.first!="color"
                    && !(fresh_image && (f.first=="file" || passive_creation_field(f.first)))) simple=false;
        } else if (simple) simple=builtin_command_route(editing->name)=="lydel";
        if (simple) {
            scene.prepare_bank_replacement(source,[&](SceneNodeId id) {
                if (id==target) return false;
                const auto binding=layer_property_banks.find(id);
                if (binding!=layer_property_banks.end() && binding->second.actual_group()) return false;
                const bool distinct=binding==layer_property_banks.end()?forked_layer_states.count(id)!=0:binding->second.distinct();
                return distinct || !layer_scene.contains(id) || source.matches_current_descriptor(id,layer_scene);
            });
        } else scene.copy_from(source,SceneRenderStateCopy::isolated_targets);
        // This function owns the complete pure section: copy_from just checked
        // this graph, limits and retained resources. The following overlay/state
        // rebinds do not copy targets, run callbacks, read resources, render or
        // mutate retained resource contents. No proof escapes to another call.
        refresh_unforked_layer_values(scene,registry,states,tree,UnforkedSceneAdmission::validated_copy,event_stamp);
    }
    void refresh_unforked_layer_values(Scene& scene, LayerEventRegistry& registry,
            LayerInteractionStates& states,const LayerTree& tree,UnforkedSceneAdmission admission,std::uint64_t event_stamp=0) const {
        auto updates=stage_unforked_layer_values(scene,registry,states,tree,admission,event_stamp);
        if (!updates.empty()) {
            auto edit=scene.stage_updates(updates);
            if (!scene.commit_edit(std::move(edit)))
                throw std::logic_error("unforked Scene projection candidate became stale");
        }
    }
    bool is_unforked_layer(SceneNodeId id) const {
        if (!layer_scene.contains(id)) return false;
        const auto binding = layer_property_banks.find(id);
        return binding == layer_property_banks.end() ? !forked_layer_states.count(id)
                                                    : !binding->second.distinct();
    }
    std::vector<SceneNodeUpdate> stage_unforked_layer_values(const Scene& scene, LayerEventRegistry& registry,
            LayerInteractionStates& states, const LayerTree& tree, UnforkedSceneAdmission admission,
            std::uint64_t event_stamp, LayerInteractionStates* changes = nullptr) const {
        // Unforked versions share live input history and drag position until their first write.
        // A local placement records only changed input values; its candidate
        // event bank still observes the same holder revisions.
        std::vector<SceneNodeUpdate> updates;
        if (event_stamp && !registry.prepare_refresh_bindings(native_layer_events,refresh_bindings,event_stamp)) event_stamp=0;
        for (const auto& item : tree.entries()) {
            const auto id = item.second.id;
            // A newly attached NEXT-only node has no CURRENT property,
            // input state or event holder to carry forward.
            if (is_unforked_layer(id)) {
                if (admission!=UnforkedSceneAdmission::validated_copy
                    || !scene.matches_current_descriptor(id,layer_scene)) {
                    if (updates.empty()) updates.reserve(scene.size());
                    auto node=layer_scene.node(id);
                    const auto& previous=scene.node_readonly(id);
                    node.properties.z=previous.properties.z;
                    node.properties.sibling_name=previous.properties.sibling_name;
                    node.properties.sibling_kind=previous.properties.sibling_kind;
                    node.intermediate_allocation=previous.intermediate_allocation;
                    updates.push_back({id,std::move(node)});
                }
                if (!registry.share_during_refresh(id,native_layer_events,refresh_bindings,event_stamp))
                    throw std::logic_error("unforked property event binding is absent");
                const auto& current = layer_interactions.at(id);
                if (changes) {
                    if (!same_plain_interaction(std::as_const(states).at(id), current))
                        changes->emplace(id, current);
                } else states.at(id) = current;
            }
        }
        return updates;
    }
    SceneNodeId layer_tween_owner_key(SceneNodeId placement, LayerTweenOwners& owners) const {
        const auto binding=layer_property_banks.find(placement);
        if (binding==layer_property_banks.end() || !binding->second.has_actual_owner()) return placement;
        const auto object=binding->second.actual_object();
        for (const auto& row:owners) if (const auto owner=row.second.lock())
            if (owner->identity()==object->identity()) return row.first;
        if (owners.size()>=LayerPropertyOwners::maximum_owners)
            throw std::length_error("actual tween owner registry exceeds its bounded domain");
        owners.emplace(placement,LayerTweenOwnerLease{object,binding->second.current_only()});
        return placement;
    }
    SceneNodeId layer_tween_owner_key(SceneNodeId placement) const {
        const auto binding=layer_property_banks.find(placement);
        if (binding!=layer_property_banks.end() && binding->second.has_actual_owner())
            for (const auto& row:layer_tween_owners) if (const auto owner=row.second.lock())
                if (owner->identity()==binding->second.actual_identity()) return row.first;
        return placement;
    }
    static void apply_actual_tween_sample(LayerPropertyValue& value,const LayerTweenSample& sample) {
        switch(sample.property) {
        case LayerTweenProperty::left:value.transform.position.x=sample.display_value;break;
        case LayerTweenProperty::top:value.transform.position.y=sample.display_value;break;
        case LayerTweenProperty::xscale:value.transform.scale.x=sample.display_value;break;
        case LayerTweenProperty::yscale:value.transform.scale.y=sample.display_value;break;
        case LayerTweenProperty::rotate:value.transform.rotation_degrees=normalize_layer_rotation(sample.display_value);break;
        case LayerTweenProperty::alpha:
            if(!std::isfinite(sample.display_value) || std::abs(sample.display_value)>1000000.f)
                throw std::out_of_range("held layer alpha tween exceeds its finite scalar budget");
            value.node.properties.opacity=sample.display_value;break;
        }
        assign_layer_transform(value.node,value.transform);
    }
    void project_layer_tween_properties(Scene& scene,LayerInteractionStates& states,
            bool pending,const std::vector<LayerPropertyWrite>& writes) const {
        if (writes.empty()) return;
        std::vector<SceneNodeUpdate> updates;
        bool preserve_cells = false;
        visit_bound_scene_nodes(scene,layer_property_banks,[&](const auto& binding,const SceneNode& prior) {
            const auto property = pending ? binding.second.next_readonly() : binding.second.current();
            const auto write = std::find_if(writes.begin(),writes.end(), [&](const auto& candidate) {
                return property.same_owner(candidate.owner);
            });
            if (write == writes.end()) return;
            auto node = project_bank_node(write->value.node, prior);
            // Use the Scene's same-topology update only when its implicit
            // allocation and cache inheritance leave the exact alias intact.
            preserve_cells |= node.kind != prior.kind || !node.matrix_cache
                || (!node.ordinary_mask_transition && prior.ordinary_mask_transition)
                || (node.kind == SceneNodeKind::image
                    ? !node.ordinary_cache || node.image != prior.image || node.source_owner != prior.source_owner
                    : bool(node.ordinary_cache))
                || (node.kind != SceneNodeKind::group && bool(node.intermediate_allocation));
            auto& state = states.at(binding.first);
            state.transform = write->value.transform;
            state.shader = write->value.shader;
            state.color_multiply = static_cast<std::int32_t>(write->value.color_multiply);
            updates.push_back({binding.first,std::move(node)});
        });
        if (updates.empty()) return;
        if (!preserve_cells) {
            auto edit = scene.stage_updates(updates);
            if (!scene.commit_edit(std::move(edit)))
                throw std::logic_error("actual tween alias projection became stale");
            return;
        }
        auto checkpoint = scene.export_checkpoint();
        for (auto& entry : checkpoint.nodes) entry.node = scene.node(entry.id);
        for (auto& update : updates) {
            const auto entry = std::find_if(checkpoint.nodes.begin(),checkpoint.nodes.end(),[&](const auto& row) {
                return row.id == update.id;
            });
            if (entry == checkpoint.nodes.end()) throw std::logic_error("actual tween alias placement is missing");
            entry->node = std::move(update.node);
        }
        auto edit = scene.stage_preserved_edit(scene.children(scene_root),checkpoint.nodes,checkpoint.next_sequence);
        if (!scene.commit_edit(std::move(edit)))
            throw std::logic_error("actual tween alias projection became stale");
    }
    static void apply_layer_tween_samples(Scene& scene,
            LayerInteractionStates& states,
            const std::vector<LayerTweenSample>& samples) {
        if (samples.empty()) return;
        scene.validate_checkpoint_capture();
        std::set<SceneNodeId> changed;
        for (const auto& sample : samples) {
            if (!scene.contains(sample.target)) continue;
            auto& transform = states.at(sample.target).transform;
            switch (sample.property) {
            case LayerTweenProperty::left: transform.position.x = sample.display_value; break;
            case LayerTweenProperty::top: transform.position.y = sample.display_value; break;
            case LayerTweenProperty::xscale: transform.scale.x = sample.display_value; break;
            case LayerTweenProperty::yscale: transform.scale.y = sample.display_value; break;
            case LayerTweenProperty::rotate: transform.rotation_degrees = normalize_layer_rotation(sample.display_value); break;
            case LayerTweenProperty::alpha: break;
            }
            changed.insert(sample.target);
        }
        // Publish one final graph candidate, including simultaneous parent and
        // child updates. A transient partial matrix is not the frame geometry.
        std::vector<SceneNodeUpdate> updates;
        updates.reserve(changed.size());
        for (const auto id : changed) {
            auto node = scene.node(id);
            assign_layer_transform(node,states.at(id).transform);
            for (const auto& sample : samples)
                if (sample.target == id && sample.property == LayerTweenProperty::alpha) {
                    if (!std::isfinite(sample.display_value))
                        throw std::out_of_range("layer alpha tween produced a nonfinite display value");
                    // Keep the held setter value. Scene's rendering modulation
                    // bounds the final opacity independently of logical queries.
                    if (std::abs(sample.display_value)>1000000.f)
                        throw std::out_of_range("held layer alpha tween exceeds the finite scalar budget");
                    node.properties.opacity = sample.display_value;
                }
            updates.push_back({id,std::move(node)});
        }
        if (updates.empty()) return;
        auto edit = scene.stage_updates(updates);
        if (!scene.commit_edit(std::move(edit)))
            throw std::logic_error("layer tween projection became stale");
    }
    struct LayerTweenScenes {
        Scene current, next, held;
        LayerEventRegistry next_events;
        LayerInteractionStates current_states, next_states, held_states;
        bool has_held = false;
        LayerTweenOwners owners;
        std::vector<std::shared_ptr<LayerOwnedChild>> leases;
        std::vector<LayerPropertyWrite> property_writes;
        explicit LayerTweenScenes(SceneLimits limits) : current(limits), next(limits), held(limits) {}
    };
    std::unique_ptr<LayerTweenScenes> prepare_layer_tween_scenes(const std::vector<LayerTweenSample>& samples,
            const LayerTweenOwners* prepared_owners=nullptr) {
        auto staged = std::make_unique<LayerTweenScenes>(layer_scene_policy);
        const auto& incoming_owners=prepared_owners?*prepared_owners:layer_tween_owners;
        if(!incoming_owners.empty()){
            auto metadata=actual_product(incoming_owners.size(),sizeof(LayerTweenOwners::value_type)+3*sizeof(void*));
            actual_add(metadata,actual_product(samples.size(),sizeof(std::shared_ptr<LayerOwnedChild>)+2*sizeof(LayerPropertyWrite)));
            admit_actual_metadata(metadata);admit_actual_projection_growth(true,buffered_layers(),samples.size()*2);
        }
        staged->owners=incoming_owners;
        std::vector<LayerTweenSample> scene_samples;
        for(const auto& sample:samples) {
            const auto found=staged->owners.find(sample.target);
            if(found==staged->owners.end()) { scene_samples.push_back(sample);continue; }
            const auto object=found->second.lock();
            if(!object)throw std::logic_error("tween setter owner retired before its Queue cancellation");
            staged->leases.push_back(object);
            const auto current=object->property(false),next=object->property(true);
            for(const auto& property:{current,next}) {
                if(!property.valid() || !layer_property_owners->owns(property))
                    throw std::logic_error("tween setter has a foreign actual property");
                auto write=std::find_if(staged->property_writes.begin(),staged->property_writes.end(),
                    [&](const auto& value){return value.owner.same_owner(property);});
                if(write==staged->property_writes.end()) {
                    staged->property_writes.push_back({property,property.snapshot()});
                    write=std::prev(staged->property_writes.end());
                }
                apply_actual_tween_sample(write->value,sample);
                if(current.same_owner(next))break;
            }
        }
        staged->current.copy_from(layer_scene,SceneRenderStateCopy::shared);
        staged->current_states = layer_interactions;
        if (buffered_layers()) {
            staged->next.copy_from(pending_layer_scene,SceneRenderStateCopy::shared);
            staged->next_states = pending_layer_interactions;
            staged->next_events = pending_layer_events;
            refresh_unforked_layers(staged->next, staged->next_events, staged->next_states, layers);
            apply_layer_tween_samples(staged->next, staged->next_states, scene_samples);
            project_layer_tween_properties(staged->next,staged->next_states,true,staged->property_writes);
            project_ordinary_property_cells(staged->next,layer_property_banks,true);
        }
        apply_layer_tween_samples(staged->current, staged->current_states, scene_samples);
        project_layer_tween_properties(staged->current,staged->current_states,false,staged->property_writes);
        project_ordinary_property_cells(staged->current,layer_property_banks,false);
        if (homing_glyph) {
            staged->held.copy_from(homing_glyph->scene,SceneRenderStateCopy::shared);
            staged->held_states = homing_glyph->states;
            for (const auto id : homing_glyph->unforked) if (staged->current.contains(id)) {
                update_bank_node(staged->held, id, staged->current.node(id));
                staged->held_states.at(id) = staged->current_states.at(id);
            }
            // Homing keeps its existing independent held Scene receiver. Its
            // direct setter projection still consumes the original target list.
            apply_layer_tween_samples(staged->held, staged->held_states, samples);
            staged->has_held = true;
        }
        return staged;
    }
    void require_layer_sync_owner() const {
        if (!script.started() || script.dialog_active() || script.scene_transition_active()
            || has_fullscreen_video() || hide_previous_status || avoid_active
            || (script.status() != 0 && script.status() != 1 && script.status() != 3 && script.status() != 4))
            throw std::logic_error("synchronous layer tween requires an ordinary owned script state");
    }
    static bool same_layer_continuation(const LayerTweenContinuation& a, const LayerTweenContinuation& b) noexcept {
        return a.queue_id() == b.queue_id() && a.authority() == b.authority();
    }
    void retire_missing_layer_tween_owners() {
        std::vector<SceneNodeId> retired;
        for(const auto& owner:layer_tween_owners) if(owner.second.expired()) retired.push_back(owner.first);
        const auto missing = [&](SceneNodeId target) {
            return !layer_tween_owners.count(target) && !layer_scene.contains(target)
                && (!buffered_layers() || !pending_layer_scene.contains(target))
                && (!homing_glyph || !homing_glyph->scene.contains(target));
        };
        for (const auto target : layer_tween_targets) if (missing(target)) retired.push_back(target);
        // A deleted wrapper without a live owner lease also loses its Report
        // tree, including completed IDs that no longer have a track.
        for (const auto target : layer_timeline.reported_owners()) if (missing(target)) retired.push_back(target);
        if (retired.empty()) return;
        std::sort(retired.begin(), retired.end());
        retired.erase(std::unique(retired.begin(), retired.end()), retired.end());
        auto cancellation = layer_timeline.stage_retire_targets(retired);
        auto targets = layer_tween_targets;
        for (auto it = targets.begin(); it != targets.end();) {
            if (!cancellation.owns_target(*it)) it = targets.erase(it);
            else ++it;
        }
        if (!layer_timeline.commit(std::move(cancellation)))
            throw std::logic_error("layer timeline retirement reservation was invalidated");
        layer_tween_targets.swap(targets);
        for(const auto id:retired)layer_tween_owners.erase(id);
    }
    void prune_layer_tween_continuations() {
        layer_tween_continuations.erase(std::remove_if(layer_tween_continuations.begin(),
            layer_tween_continuations.end(), [&](const auto& recovery) {
                return !layer_timeline.can_continue(recovery.token);
            }), layer_tween_continuations.end());
    }
    void perform_layer_tween_action(const ScriptTag& block) {
        const auto action = layer_tween_completion_action(block);
        if (action == LayerTweenCompletionAction::release_sync) {
            script.set_status(0); click_waiting = false;
        } else if (action == LayerTweenCompletionAction::delete_target) {
            const ScriptTag deletion{"lydel", {{"id", block.parameters.at("id")}}, block.source, block.line};
            edit_ordinary_layer(deletion);
            record_bows_stage_command(deletion);
        } else if (action == LayerTweenCompletionAction::event && !layer_events_suppressed) {
            const auto status = static_cast<std::uint32_t>(script.status());
            if (status == 0 || status == 1 || status == 3 || status == 4) dispatch_mode_event(block);
            else deferred_layer_events.push_block(block);
        }
    }
    void mark_layer_tween_action_attempted(const LayerTweenContinuation& token) {
        const auto found = std::find_if(layer_tween_continuations.begin(), layer_tween_continuations.end(),
            [&](const auto& recovery) { return same_layer_continuation(recovery.token, token); });
        if (found == layer_tween_continuations.end())
            throw std::logic_error("layer Queue action lost its owning recovery record");
        found->attempted = true;
    }
    void attempt_layer_tween_action(const LayerTweenContinuation& token, const ScriptTag& block) {
        const auto action = layer_tween_completion_action(block);
        const auto status = static_cast<std::uint32_t>(script.status());
        if (action == LayerTweenCompletionAction::event && !layer_events_suppressed
            && status != 0 && status != 1 && status != 3 && status != 4) {
            // Allocation failure before deferral ownership is not an attempted
            // listener. Preserve the block for a subsequent safe retry.
            deferred_layer_events.push_block(block);
            mark_layer_tween_action_attempted(token);
            return;
        }
        // Publish the attempt bit before a Lua action can throw or re-enter.
        // Reacquire records afterward; callbacks can replace their storage.
        mark_layer_tween_action_attempted(token);
        perform_layer_tween_action(block);
    }
    void continue_layer_tween(LayerTweenContinuation token) {
        struct Guard { bool& active; bool previous; explicit Guard(bool& value) : active(value), previous(value) { active = true; }
            ~Guard() { active = previous; } } guard(draining_layer_continuations);
        for (std::size_t count = 0; count <= LayerTimeline::maximum_segments_per_sequence; ++count) {
            retire_missing_layer_tween_owners();
            if (!layer_timeline.can_continue(token)) { prune_layer_tween_continuations(); return; }
            const auto live = std::find_if(layer_tween_continuations.begin(), layer_tween_continuations.end(),
                [&](const auto& recovery) { return same_layer_continuation(recovery.token, token); });
            if (live == layer_tween_continuations.end())
                throw std::logic_error("layer Queue continuation lost its owning action record");
            const bool already_attempted = live->attempted;
            const auto action = live->action;
            if (!already_attempted) {
                if (!action) throw std::logic_error("layer Queue continuation has no owning action");
                // A caught reentrant Finish can leave a new barrier whose
                // action was never reached. Attempt its owned block before
                // acknowledging that authority, even inside this drain loop.
                attempt_layer_tween_action(token, *action);
                retire_missing_layer_tween_owners();
                if (!layer_timeline.can_continue(token)) { prune_layer_tween_continuations(); return; }
            }
            if (count == LayerTimeline::maximum_segments_per_sequence)
                throw std::length_error("layer Queue continuation exceeds the admitted child budget");
            auto update = layer_timeline.stage_continue(token);
            auto staged = prepare_layer_tween_scenes(update.samples());
            auto targets = layer_tween_targets;
            for (auto it = targets.begin(); it != targets.end();) {
                if (!update.owns_target(*it)) it = targets.erase(it);
                else ++it;
            }
            // Removing the old token is part of commit. Discard or preparation
            // failure leaves its exact authority available for a later retry.
            publish_layer_tween(std::move(update), *staged, targets, token);
            prune_layer_tween_continuations();
            const auto next = std::find_if(layer_tween_continuations.begin(), layer_tween_continuations.end(),
                [&](const auto& candidate) { return candidate.token.queue_id() == token.queue_id(); });
            if (next == layer_tween_continuations.end()) return;
            token = next->token;
        }
    }
    void resume_layer_tween_actions() {
        prune_layer_tween_continuations();
        const auto attempted = layer_tween_continuations;
        for (const auto& recovery : attempted) {
            if (!layer_timeline.can_continue(recovery.token)) continue;
            const auto live = std::find_if(layer_tween_continuations.begin(), layer_tween_continuations.end(),
                [&](const auto& item) { return same_layer_continuation(item.token, recovery.token); });
            if (live == layer_tween_continuations.end()) continue;
            const bool already_attempted = live->attempted;
            const auto action = live->action;
            if (!already_attempted) attempt_layer_tween_action(recovery.token, *action);
            continue_layer_tween(recovery.token);
        }
    }
    void publish_layer_tween(LayerTimelineUpdate&& update, LayerTweenScenes& staged,
                             std::set<SceneNodeId>& targets,
                             std::optional<LayerTweenContinuation> acknowledged = std::nullopt) {
        // Own the final blocks before commit invalidates samples(). The native
        // listener is penetration=true: completion is independent of Stage's
        // type0 one-shot, while the shared listener suppression still applies.
        std::vector<LayerTweenSample> immediate;
        std::vector<LayerTweenContinuation> deferred_actions;
        auto recovery = layer_tween_continuations;
        if (acknowledged) recovery.erase(std::remove_if(recovery.begin(), recovery.end(),
            [&](const auto& item) { return same_layer_continuation(item.token, *acknowledged); }), recovery.end());
        for (const auto& sample : update.samples()) if (sample.continuation) {
            if (recovery.size() >= 2 * LayerTimeline::maximum_tracks)
                throw std::length_error("layer Queue recovery token budget exceeded");
            recovery.push_back({*sample.continuation, sample.completion, false});
        }
        std::vector<std::shared_ptr<const ScriptTag>> deferred;
        std::optional<DeferredLayerAppend> append;
        const auto status = static_cast<std::uint32_t>(script.status());
        const bool defer = status != 0 && status != 1 && status != 3 && status != 4;
        for (const auto& sample : update.samples()) {
            if (!sample.completed || !sample.completion) continue;
            const auto action = layer_tween_completion_action(*sample.completion);
            if (action == LayerTweenCompletionAction::event) {
                if (layer_events_suppressed) {
                    if (sample.continuation) deferred_actions.push_back(*sample.continuation);
                    continue;
                }
                // Validate the actual DispatchEvent boundary before publishing
                // endpoints. Its later Lua effects/errors are never rolled back.
                validate_event({sample.completion->name, sample.completion->parameters});
                if (defer) {
                    deferred.push_back(sample.completion);
                    if (sample.continuation) deferred_actions.push_back(*sample.continuation);
                } else immediate.push_back(sample);
            } else if (action != LayerTweenCompletionAction::none) {
                // Reject foreign status owners before retiring the track or
                // publishing its endpoint. A later retry retains the action.
                if (action == LayerTweenCompletionAction::release_sync) require_layer_sync_owner();
                if (action == LayerTweenCompletionAction::delete_target
                    && !sample.completion->parameters.count("id"))
                    throw std::invalid_argument("tween deletion requires its captured layer name");
                immediate.push_back(sample);
            }
        }
        if (!deferred.empty()) append.emplace(deferred_layer_events.stage_append_blocks(deferred));
        if (!layer_timeline.can_commit(update)
            || (append && !deferred_layer_events.can_commit_append(*append)))
            throw std::logic_error("layer timeline reservation was invalidated");
        auto property_writes=std::move(staged.property_writes);
        std::set<SceneNodeId> sampled_properties;
        for(const auto& sample : update.samples())sampled_properties.insert(sample.target);
        for(const auto id : sampled_properties) {
            if(staged.owners.count(id))continue; // Already evaluated on the captured actual wrapper.
            const auto binding=layer_property_banks.find(id);
            if(binding==layer_property_banks.end())continue; // Existing subtype's actual owner has its own producer.
            const auto current=binding->second.current(),next=binding->second.next_readonly();
            if(staged.current.contains(id))
                append_ordinary_property_write(property_writes,current,staged.current.node(id),
                    staged.current_states.at(id),native_layer_events,id);
            if(buffered_layers() && staged.next.contains(id)
                && (!staged.current.contains(id)||!current.same_owner(next)))
                append_ordinary_property_write(property_writes,next,staged.next.node(id),
                    staged.next_states.at(id),staged.next_events,id);
        }
        auto property_publication=prepare_ordinary_property_publication(std::move(property_writes));
        auto event_publication = prepare_event_publication({buffered_layers() ? &staged.next_events : nullptr});
        precheck_ordinary_property_publication(property_publication);
        // No callbacks or allocation can invalidate these owner-thread
        // reservations between preflight and the complete value publication.
        if (!layer_timeline.commit(std::move(update))) std::terminate();
        commit_ordinary_property_publication(std::move(property_publication));
        commit_event_publication(std::move(event_publication));
        layer_tween_continuations.swap(recovery);
        layer_scene.swap(staged.current);
        layer_interactions.swap(staged.current_states);
        if (buffered_layers()) {
            pending_layer_scene.swap(staged.next);
            pending_layer_interactions.swap(staged.next_states);
            pending_layer_events.swap(staged.next_events);
        }
        layer_tween_targets.swap(targets);
        layer_tween_owners.swap(staged.owners);
        if (staged.has_held) {
            homing_glyph->scene.swap(staged.held);
            homing_glyph->states.swap(staged.held_states);
        }
        if (append && !deferred_layer_events.commit_append(std::move(*append))) std::terminate();
        append.reset();
        for (const auto& token : deferred_actions)
            if (layer_timeline.can_continue(token)) mark_layer_tween_action_attempted(token);
        // A Queue action barrier retains its future children. Only a successful
        // listener attempt/owned deferral advances that same Queue at its old now.
        for (const auto& sample : immediate) {
            if (sample.continuation && !layer_timeline.can_continue(*sample.continuation)) continue;
            if (sample.continuation) attempt_layer_tween_action(*sample.continuation, *sample.completion);
            else perform_layer_tween_action(*sample.completion);
            if (sample.continuation && !draining_layer_continuations)
                continue_layer_tween(*sample.continuation);
        }
        if (!draining_layer_continuations)
            for (const auto& token : deferred_actions) continue_layer_tween(token);
    }
    static std::optional<ScriptTag> bows_tween_endpoint(const ScriptTag& tag,
                                                        const LayerTweenRequest& request) {
        const auto deleting = tag.parameters.find("delete");
        if (request.loop == -1 || request.yoyo == -1
            || (deleting != tag.parameters.end() && deleting->second != "0"))
            return std::nullopt;

        const bool returns_to_start = request.loop == 0 && request.yoyo % 2 != 0;
        const auto value = tag.parameters.find(returns_to_start ? "from" : "to");
        return ScriptTag{"lyprop",
            {{"id", tag.parameters.at("id")},
             {tag.parameters.at("param"), value == tag.parameters.end() ? std::string{} : value->second}},
            {}, -1};
    }
    void schedule_layer_tween(const ScriptTag& tag, bool restoring_bows = false) {
        require_input_owner();
        if (editing_layer_state || loading_asb_program)
            throw std::logic_error("layer tween during layer or ASB preparation is unsupported");
        const auto name = tag.parameters.find("id");
        const auto target = name == tag.parameters.end() ? std::nullopt : layers.lookup(name->second);
        // Layered messages use the Scene wrapper for transforms and opacity.
        if (!target) {
            if (native_command_returns()) {
                observe_runtime_diagnostic("layer_target_missing", tag.source,
                    "lytween: layer '" + (name != tag.parameters.end() ? name->second : "") + "' was not found", tag);
                return;
            }
            if (name == tag.parameters.end()) throw std::invalid_argument("lytween requires an existing layer id");
            throw std::logic_error("lytween requires an existing layer target");
        }
        const auto request = prepare_layer_tween_request(tag);
        const auto saved_endpoint = bows_tween_endpoint(tag, request);
        const auto& saved_command = saved_endpoint ? *saved_endpoint : tag;
        if (restoring_bows && saved_endpoint) {
            // Earlier Bridge BOWS slots contain raw finite tweens. Restore their
            // endpoint without starting the old animation or its callback again.
            edit_ordinary_layer(saved_command);
            record_bows_stage_command(saved_command);
            return;
        }
        auto owners=layer_tween_sequence?layer_tween_sequence->owners:layer_tween_owners;
        const auto target_key=layer_tween_owner_key(target->id,owners);
        const auto ease = tag.parameters.find("ease");
        if (native_command_returns() && ease != tag.parameters.end() && request.ease == LayerTweenEase::linear
            && ease->second != "none" && ease->second != "linear")
            observe_runtime_diagnostic("tween_ease_fallback", tag.source, "unknown ease uses the native default: " + ease->second, tag);
        const bool synchronous = request.completion
            && layer_tween_completion_action(*request.completion) == LayerTweenCompletionAction::release_sync;
        if (synchronous) require_layer_sync_owner();
        if (layer_tween_sequence) {
            auto& sequence = *layer_tween_sequence;
            if (sequence.children.size() >= LayerTimeline::maximum_segments_per_sequence)
                throw std::length_error("tweenset child budget exceeded");
            sequence.children.push_back({target_key, request});
            sequence.owners.swap(owners);
            record_bows_stage_command(saved_command);
            return;
        }
        auto update = layer_timeline.stage_schedule(target_key, request);
        auto endpoint = update.samples();
        endpoint.front().value = request.to;
        endpoint.front().display_value = request.property == LayerTweenProperty::alpha ? request.to / 255.f
            : (request.property == LayerTweenProperty::xscale || request.property == LayerTweenProperty::yscale)
                ? request.to / 100.f : request.to;
        // Reject endpoints outside the real Scene consumer before admitting a
        // track. Each later combined frame is independently staged as well.
        (void)prepare_layer_tween_scenes(endpoint,&owners);
        auto staged = prepare_layer_tween_scenes(update.samples(),&owners);
        auto targets = layer_tween_targets;
        targets.insert(target_key);
        publish_layer_tween(std::move(update), *staged, targets);
        if (synchronous) {
            script.set_status(4);
            click_waiting = false;
        }
        record_bows_stage_command(saved_command);
    }
    void consume_tween_sequence(const ScriptTag& tag) {
        require_input_owner();
        if (editing_layer_state || loading_asb_program)
            throw std::logic_error("tweenset during layer or ASB preparation is unsupported");
        for (const auto& field : tag.parameters)
            if (field.first != "eq")
                { if (!command_log_and_return) throw std::invalid_argument("unsupported tweenset field: " + field.first); }
        if (tag.name == "tweenset") {
            if (layer_tween_sequence) {
                if (native_command_returns()) return;
                throw std::logic_error("nested tweenset is unsupported");
            }
            layer_tween_sequence.emplace();
            layer_tween_sequence->owners=layer_tween_owners;
            return;
        }
        if (!layer_tween_sequence || layer_tween_sequence->children.empty()) {
            if (!native_command_returns()) throw std::logic_error("closing tweenset requires collected segments");
            layer_tween_sequence.reset();
            observe_runtime_diagnostic("empty_tweenset", tag.source, "closing tweenset has no valid segments", tag);
            return;
        }
        const auto& sequence = *layer_tween_sequence;
        auto update = layer_timeline.stage_schedule_group(sequence.children);
        bool synchronous = false;
        // The live producer and both banks stay fixed throughout this
        // validation pass. Check each bit-identical setter value once.
        std::set<std::tuple<SceneNodeId,LayerTweenProperty,std::array<unsigned char,sizeof(float)>>> checked_endpoints;
        for (const auto& child : sequence.children) {
            const auto& request = child.request;
            synchronous = synchronous || (request.completion
                && layer_tween_completion_action(*request.completion) == LayerTweenCompletionAction::release_sync);
            LayerTweenSample sample;
            sample.target = child.target;
            sample.property = request.property;
            for (const float endpoint : {request.from, request.to}) {
                std::array<unsigned char,sizeof(float)> bits{};
                std::memcpy(bits.data(), &endpoint, bits.size());
                if (!checked_endpoints.emplace(child.target, request.property, bits).second) continue;
                sample.value = endpoint;
                sample.display_value = request.property == LayerTweenProperty::alpha ? endpoint / 255.f
                    : (request.property == LayerTweenProperty::xscale || request.property == LayerTweenProperty::yscale)
                        ? endpoint / 100.f : endpoint;
                (void)prepare_layer_tween_scenes({sample},&sequence.owners);
            }
        }
        if (synchronous) require_layer_sync_owner();
        auto staged = prepare_layer_tween_scenes(update.samples(),&sequence.owners);
        auto targets = layer_tween_targets;
        for (const auto& child : sequence.children) targets.insert(child.target);
        publish_layer_tween(std::move(update), *staged, targets);
        layer_tween_sequence.reset();
        if (synchronous) {
            script.set_status(4);
            click_waiting = false;
        }
    }
    void finish_layer_tweens(const ScriptTag& tag) {
        require_input_owner();
        if (editing_layer_state || loading_asb_program)
            throw std::logic_error("layer tween finish during layer or ASB preparation is unsupported");
        const auto name = tag.parameters.find("id");
        for (const auto& field : tag.parameters)
            if (field.first != "id" && !event_routing_field(tag, field.first))
                { if (!command_log_and_return) throw std::invalid_argument("unsupported lytweendel field: " + field.first); }
        // Resolve next once. A new same-named wrapper cannot finish the old
        // current wrapper's tracks, and a missing ordinary owner is empty.
        // CommandLytweendel reads the id map slot with an empty default.
        // This selects the ordinary empty-name path, including when it exists.
        const auto target = layers.lookup(name == tag.parameters.end() ? std::string_view{} : name->second);
        if (!target) return;
        // A layered message is a normal wrapper in this tree. Finish only that
        // wrapper's registered layer tracks; its text/glyph/outgoing timelines
        // belong to the distinct TextOwner and are not Text CancelTween.
        const auto target_key=layer_tween_owner_key(target->id);
        auto update = layer_timeline.stage_finish(target_key);
        auto staged = prepare_layer_tween_scenes(update.samples());
        auto targets = layer_tween_targets;
        for (auto it = targets.begin(); it != targets.end(); ) {
            if (!update.owns_target(*it)) it = targets.erase(it);
            else ++it;
        }
        publish_layer_tween(std::move(update), *staged, targets);
    }
    void advance_layer_tweens(std::uint32_t now) {
        retire_missing_layer_tween_owners();
        resume_layer_tween_actions();
        if (layer_tween_targets.empty()) return;
        std::set<SceneNodeId> targets;
        auto update = layer_timeline.stage_advance(now);
        targets.clear();
        for (const auto target : layer_tween_targets)
            if (update.owns_target(target)) targets.insert(target);
        auto staged = prepare_layer_tween_scenes(update.samples());
        publish_layer_tween(std::move(update), *staged, targets);
    }
    static SceneNode anime_node(SceneNodeId id, const AnimeCommands& animation, const AnimeImages& images) {
        const auto sample = animation.sample(id);
        if (!sample) throw std::logic_error("anime identity has no retained frame");
        return make_anime_frame_node(*sample->frame, images.at(id).at(sample->frame_time_ms));
    }
    static Point anime_logical_dimensions(SceneNodeId id, const AnimeCommands& animation,
                                          const AnimeImages& images) {
        const auto first = animation.initial_frame(id);
        if (!first) return {};
        const auto track = images.find(id);
        if (track == images.end()) throw std::logic_error("anime key-zero image owner is missing");
        const auto zero = track->second.find(0);
        if (zero == track->second.end() || !zero->second)
            throw std::logic_error("anime key-zero image is missing");
        return {first->source && first->source->width ? double(first->source->width) : double(zero->second->width),
                first->source && first->source->height ? double(first->source->height) : double(zero->second->height)};
    }
    static Point video_logical_dimensions(const SceneNode& node, const LayerInteraction& state) {
        // A selected ordinary inner layer retains its input surface separately
        // from the decoder's current CPU frame. Clip priority is per dimension.
        if (!state.surface_width || !state.surface_height) return {};
        const auto& clip = node.intermediate.local_extent;
        return {clip && clip->width ? double(clip->width) : double(state.surface_width),
                clip && clip->height ? double(clip->height) : double(state.surface_height)};
    }
    static std::shared_ptr<const SceneLogicalEnvelope> logical_surface_envelope(
            SceneLogicalEnvelopeKind kind, Point dimensions) {
        auto descriptor = std::make_shared<SceneLogicalEnvelope>();
        descriptor->kind = kind;
        descriptor->objects.push_back({UINT32_MAX, {}, dimensions.x, dimensions.y, true});
        return descriptor;
    }
    static SceneNode project_bank_node(SceneNode node, const SceneNode& previous) {
        // Preserve receiving-bank placement and allocation.
        node.properties.z = previous.properties.z;
        node.properties.sibling_name = previous.properties.sibling_name;
        node.properties.sibling_kind = previous.properties.sibling_kind;
        node.intermediate_allocation = previous.intermediate_allocation;
        return node;
    }
    static void update_bank_node(Scene& receiver, SceneNodeId id, SceneNode node) {
        receiver.update(id, project_bank_node(std::move(node), receiver.node_readonly(id)));
    }
    static bool same_affine(const Affine2D& a, const Affine2D& b) noexcept {
        return a.a == b.a && a.b == b.b && a.c == b.c && a.d == b.d && a.tx == b.tx && a.ty == b.ty;
    }
    static bool same_logical_envelope(const std::shared_ptr<const SceneLogicalEnvelope>& a,
            const std::shared_ptr<const SceneLogicalEnvelope>& b) noexcept {
        if (a == b) return true;
        if (!a || !b || a->kind != b->kind || a->objects.size() != b->objects.size()) return false;
        for (std::size_t i = 0; i < a->objects.size(); ++i) {
            const auto& x = a->objects[i];
            const auto& y = b->objects[i];
            if (x.parent != y.parent || x.contributes_rectangle != y.contributes_rectangle
                || x.width != y.width || x.height != y.height
                || !same_affine(x.transform, y.transform)) return false;
        }
        return true;
    }
    void populate_scene_envelopes(Scene& scene,
            const LayerInteractionStates& states,
            const AnimeCommands& animation, const AnimeImages& images,
            bool publish_text_ready = true, BowsTextEnvelopes* bows_text = nullptr) const {
        refresh_backlog_views();
        project_actual_backlog_positions(scene);
        for (const auto& item : sliders) if (scene.contains(item.first)) {
            auto next_envelope = ui_content_envelope(item.second->draw_quads());
            if (same_logical_envelope(scene.node_readonly(item.first).logical_envelope, next_envelope)) continue;
            auto node = scene.node(item.first);
            node.logical_envelope = std::move(next_envelope);
            scene.update(item.first, std::move(node));
        }
        for (const auto& item : images) if (scene.contains(item.first)) {
            auto next_envelope = logical_surface_envelope(SceneLogicalEnvelopeKind::anime_key0,
                anime_logical_dimensions(item.first, animation, images));
            if (same_logical_envelope(scene.node_readonly(item.first).logical_envelope, next_envelope)) continue;
            auto node = scene.node(item.first);
            node.logical_envelope = std::move(next_envelope);
            scene.update(item.first, std::move(node));
        }
        for (const auto& item : video_layers) if (scene.contains(item.first)) {
            const auto state = states.find(item.first);
            if (state == states.end()) throw std::logic_error("video selected geometry owner is missing");
            const auto& existing = scene.node_readonly(item.first);
            auto next_envelope = logical_surface_envelope(SceneLogicalEnvelopeKind::video_selected_ilayer,
                video_logical_dimensions(existing, state->second));
            if (same_logical_envelope(existing.logical_envelope, next_envelope)) continue;
            auto node = scene.node(item.first);
            node.logical_envelope = std::move(next_envelope);
            scene.update(item.first, std::move(node));
        }
        if (publish_text_ready || (bows_text && std::fegetround() != FE_TONEAREST)) bows_text = nullptr;
        for (const auto& item : message_roots) if (scene.contains(item.first)) {
            std::shared_ptr<const SceneLogicalEnvelope> next_envelope;
            if (bows_text) {
                auto [cached, inserted] = bows_text->try_emplace(item.first);
                if (inserted) cached->second = text_layers.owner_logical_envelope(item.second, false);
                next_envelope = cached->second;
            } else {
                next_envelope = text_layers.owner_logical_envelope(item.second, publish_text_ready,
                    scene.node_readonly(item.first).logical_envelope);
            }
            if (same_logical_envelope(scene.node_readonly(item.first).logical_envelope, next_envelope)) continue;
            auto node = scene.node(item.first);
            node.logical_envelope = std::move(next_envelope);
            scene.update(item.first, std::move(node));
        }
    }
    static SceneContent anime_content(const Scene& scene, const AnimeCommands& animation, const AnimeImages& images) {
        SceneContent content;
        for (const auto& item : images) {
            if (!scene.contains(item.first)) continue;
            auto node = anime_node(item.first, animation, images);
            if (!node.properties.visible) continue;
            auto tint = node.properties.tint;
            tint.a *= node.properties.opacity;
            DrawQuad draw;
            draw.image = node.image; draw.transform = node.properties.transform; draw.bounds = node.bounds;
            draw.source = node.source; draw.tint = tint; draw.sampling = node.sampling;
            content[item.first].push_back(std::move(draw));
        }
        return content;
    }
    void collect_anime() noexcept {
        for (auto it = anime_images.begin(); it != anime_images.end();) {
            if (layer_scene.contains(it->first) || (buffered_layers() && pending_layer_scene.contains(it->first))
                || (homing_glyph && homing_glyph->scene.contains(it->first))) ++it;
            else { anime.erase(it->first); it = anime_images.erase(it); }
        }
    }
    void collect_video() noexcept {
        // A restored Scene can drop the old handle before its frame is
        // admitted. Keep the decoder alive until the load has a decision.
        if (restoring_bows_transaction) return;
        for (auto it = video_layers.begin(); it != video_layers.end();) {
            if (layer_scene.contains(it->first) || (buffered_layers() && pending_layer_scene.contains(it->first))
                || (homing_glyph && homing_glyph->scene.contains(it->first))) ++it;
            else {
                video->retire(it->second);
                it = video_layers.erase(it);
            }
        }
    }
    using VideoSource = std::pair<std::string, std::unique_ptr<ResourceStream>>;
    VideoSource open_video_source(std::string_view file) const {
        const auto resolved = magic_paths.resolve(file);
        if (!resolved) throw std::invalid_argument("video resource alias is not registered");
        auto key = *resolved;
        auto stream = resources->open(key, video_stream_limits);
        if (!stream) {
            const auto slash = resolved->find_last_of('/');
            const auto dot = resolved->find_last_of('.');
            if (dot != std::string::npos && (slash == std::string::npos || dot > slash))
                throw std::invalid_argument("video resource was not found: " + *resolved);
            // A bounded extensionless Theora lookup; existing malformed media
            // never falls through to a second file or filesystem backend.
            key += ".ogv";
            stream = resources->open(key, video_stream_limits);
        }
        if (!stream) throw std::invalid_argument("video resource was not found: " + *resolved);
        return {std::move(key), std::move(stream)};
    }
    std::unique_ptr<VideoDecoder> video_decoder(VideoSource source, bool layer, bool loop) const {
        auto& key = source.first;
        std::unique_ptr<ResourceStream> alpha;
        const auto dot = key.find_last_of('.');
        if (layer && dot != std::string::npos && key.compare(dot, std::string::npos, ".ogv") == 0)
            alpha = resources->open(key.substr(0, dot) + "_m.ogv", video_stream_limits);
        const auto alpha_end = layer && !loop ? VideoAlphaEndPolicy::retain_last_frame
                                              : VideoAlphaEndPolicy::require_matching_frames;
        const auto use = layer ? detail::VideoResourceUse::named_layer : detail::VideoResourceUse::ordinary;
        return detail::open_resource_video_decoder(std::move(source.second), video_decode_limits,
                                                   std::move(alpha), alpha_end, use);
    }
    void drain_view_input() {
        input_controller.drain_touches();
        touch_release = {};
        for (std::int32_t key = 0; key < 256; ++key)
            if (key_input.owns(key)) key_input.cancel_press(key);
        key_input.advance();
        key_overrides.fill(0);
        // The drain above already advanced the queue in this frame. A script
        // re-entry must not advance it (or the touch clock) a second time.
        key_input_phase_ready = script_frame || key_input_phase_ready;
    }
    void consume_video(const ScriptTag& tag) {
        require_input_owner();
        if (!video) throw std::logic_error("video requires the explicit resource video backend");
        if (reading_script_resource || loading_asb_program || editing_layer_state || scene_transition
            || hide_previous_status || avoid_active || has_fullscreen_video() || script.dialog_active())
            throw std::logic_error("video requires the ordinary owner view");
        const auto request = prepare_video_command(tag);
        if (!request.layer && restoring_bows_transaction)
            throw std::logic_error("fullscreen video cannot start inside BOWS stage replay");
        const auto clock = script_stepping ? std::uint64_t(script_now) : host->milliseconds();
        if (clock > UINT32_MAX) throw std::out_of_range("video requires a nonwrapping uint32 owner clock");
        if (native_command_returns() && request.layer) {
            ScriptTag remove; remove.name = "lydel"; remove.parameters["id"] = *request.layer;
            edit_ordinary_layer(remove);
        }
        auto source = open_video_source(request.file);
        std::unique_ptr<VideoDecoder> decoder;
        if (!request.layer && open_platform_movie) {
            std::shared_ptr<const ResourceStream> stream(std::move(source.second));
            if (!script.started() || (script.status() != 0 && script.status() != 1
                && script.status() != 3 && script.status() != 4))
                throw std::logic_error("fullscreen video requires a started ordinary caret");
            const auto gain = fullscreen_video_gain(variables);
            auto owner = open_platform_movie(source.first, stream, request, gain, video_decode_limits);
            if (owner) {
                if (video->stats().tracks >= video_service_limits.max_tracks)
                    throw std::length_error("video track-count limit exceeded");
                drain_view_input();
                script.enter_fullscreen_video();
                input_controller.set_use_touch_hold(false);
                platform_movie = std::move(owner);
                platform_movie_source = std::move(stream);
                platform_movie_gain = gain;
                fullscreen_video_backend = request.requested_backend;
                fullscreen_video_aspect = request.aspect_policy;
                fullscreen_video_skip = request.skip_policy;
                change_wait(false);
                return;
            }
            decoder = open_fullscreen_video_fallback(std::move(stream), video_decode_limits, 0);
        } else {
            decoder = video_decoder(std::move(source), request.layer.has_value(), request.loop);
        }
        const auto metadata = decoder->metadata();
        if (!request.layer) {
            if (!script.started() || (script.status() != 0 && script.status() != 1
                && script.status() != 3 && script.status() != 4))
                throw std::logic_error("fullscreen video requires a started ordinary caret");
            const auto gain = fullscreen_video_gain(variables);
            FullscreenVideoPresentation presentation(request.requested_backend, metadata.width, metadata.height);
            const auto handle = video->start(std::move(decoder),
                                              {false, request.skip_policy != VideoSkipPolicy::none, gain},
                                              static_cast<std::uint32_t>(clock));
            try {
                drain_view_input();
                script.enter_fullscreen_video();
                input_controller.set_use_touch_hold(false);
            } catch (...) { video->retire(handle); throw; }
            fullscreen_video = handle;
            fullscreen_video_presentation = std::move(presentation);
            fullscreen_video_backend = request.requested_backend;
            fullscreen_video_aspect = request.aspect_policy;
            fullscreen_video_skip = request.skip_policy;
            change_wait(false);
            return;
        }
        auto tree = layers;
        auto events = buffered_layers() ? pending_layer_events : native_layer_events;
        auto states = buffered_layers() ? pending_layer_interactions : layer_interactions;
        auto tracks = video_layers;
        auto bindings = layer_property_banks;
        Scene scene(layer_scene_policy);
        scene.copy_from(buffered_layers() ? pending_layer_scene : layer_scene);
        if (buffered_layers()) refresh_unforked_layers(scene, events, states, tree);
        const auto changes = tree.stage_replace(*request.layer);
        events.erase_nodes(changes.removed_ids);
        for (const auto id : changes.removed_ids) states.erase(id);
        std::vector<SceneNewNode> created;
        for (const auto& entry : changes.created) {
            SceneNode node;
            node.properties.z = entry.sibling;
            node.properties.sibling_name = entry.sibling_name;
            node.properties.sibling_kind = entry.sibling_kind;
            LayerInteraction interaction;
            if (entry.id == changes.leaf_id) {
                if (!events.attach(entry.id)) throw std::length_error("video layer event identity capacity exceeded");
            } else {
                // SetChild creates ordinary parent Groups even when the leaf
                // is a video. Register their real banks at creation, before
                // a later lyprop selects one of these parents for writing.
                const auto property = create_ordinary_property(bindings,entry.id,node,interaction,events,
                    OrdinaryLayerProducer::plain_group,
                    entry.name.substr(entry.name.rfind('.')==std::string::npos?0:entry.name.rfind('.')+1));
                const auto& value = *property.value_readonly();
                node.matrix_cache = value.node.matrix_cache;
                node.ordinary_cache = value.node.ordinary_cache;
                node.ordinary_mask_transition = value.node.ordinary_mask_transition;
            }
            created.push_back({entry.id, std::move(node), entry.parent});
            states.emplace(entry.id, std::move(interaction));
        }
        auto& target = states.at(changes.leaf_id);
        target.surface_width = metadata.width;
        target.surface_height = metadata.height;
        for (auto& entry : created) if (entry.id == changes.leaf_id)
            entry.node.logical_envelope = logical_surface_envelope(SceneLogicalEnvelopeKind::video_selected_ilayer,
                {double(metadata.width), double(metadata.height)});
        tracks.emplace(changes.leaf_id, 0); // Reserve before the service publishes its handle.
        auto edit = scene.stage_edit(changes.remove_roots, std::move(created));
        if (!scene.commit_edit(std::move(edit))) throw std::logic_error("video graph edit was invalidated");
        std::vector<LayerPropertyView> retired_properties;
        prune_ordinary_property_bindings(bindings,buffered_layers()?layer_scene:scene,scene,retired_properties);
        auto domain=prepare_actual_domain(bindings,buffered_layers()?layer_scene:scene,scene,
            buffered_layers()?native_layer_events:events,events);
        auto properties=prepare_ordinary_property_publication({},std::move(retired_properties),std::move(domain));
        precheck_ordinary_property_publication(properties);
        const auto handle = video->start(std::move(decoder),
                                          {request.loop, false, 1000, VideoClockSource::display},
                                          static_cast<std::uint32_t>(clock));
        tracks.at(changes.leaf_id) = handle;
        try {
            if (screen_dimensions) {
                TextDrawPreparation preparation(text_layers, true);
                Scene preflight(layer_scene_policy);
                preflight.copy_from(scene);
                populate_scene_envelopes(preflight, states, anime, anime_images, false);
                auto content = message_content(preflight, unsigned(screen_dimensions->width),
                    unsigned(screen_dimensions->height), false);
                if (const auto image = video->image(handle)) {
                    DrawQuad quad; quad.image = image;
                    quad.bounds = {0, 0, double(metadata.width), double(metadata.height)};
                    content.quads[changes.leaf_id].push_back(std::move(quad));
                }
                const auto renderer = std::dynamic_pointer_cast<SceneIntermediateRenderer>(rebuild_options.layer_gpu_renderer);
                auto* const retain = (buffered_layers() ? next_raster_cache : current_raster_cache).get();
                preflight.preflight(unsigned(screen_dimensions->width), unsigned(screen_dimensions->height),
                                    {0, 0, 0, 0}, content.quads, {}, content.attachments, retain, renderer);
            }
        } catch (...) { video->retire(handle); throw; }
        EventPublication event_publication;
        try { event_publication = prepare_event_publication({&events});precheck_ordinary_property_publication(properties); }
        catch (...) { video->retire(handle); throw; }
        commit_ordinary_property_publication(std::move(properties));publish_ordinary_bindings(bindings);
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
        }
        layers.swap(tree);
        video_layers.swap(tracks);
        collect_message_roots();
    }
    static bool video_finish_command(std::string_view name) noexcept {
        return name == "setonvideofinish" || name == "delonvideofinish";
    }
    void register_video_finish(const ScriptTag& block) {
        require_input_owner();
        if (reading_script_resource || loading_asb_program || editing_layer_state)
            throw std::logic_error("video finish registration during resource/loading/preparation is unsupported");
        const auto id = block.parameters.find("id");
        if (id == block.parameters.end() || !video) return;
        const auto layer = layers.lookup(id->second);
        if (!layer) return;
        const auto found = video_layers.find(layer->id);
        if (found == video_layers.end() || !video->contains(found->second)) return;
        if (block.name == "delonvideofinish") {
            video->set_finish_listener(found->second, {});
            return;
        }
        validate_tag(block);
        auto captured = std::make_shared<const ScriptTag>(block);
        video->set_finish_listener(found->second, [this, captured = std::move(captured)] {
            // Native penetrating type0 bypasses per-frame input suppression.
            deliver_owned_layer_event(*captured);
        });
    }
    void deliver_video_completions() {
        if (consuming_video_completions) throw std::logic_error("video completion delivery is not reentrant");
        consuming_video_completions = true;
        struct Reset { bool& flag; ~Reset() { flag = false; } } reset{consuming_video_completions};
        while (video_completion_index < video_completions.size()) {
            // Consume before invoking; an error cannot replay this event or
            // discard the remaining owning callbacks on the next frame.
            auto listener = std::move(video_completions[video_completion_index++].finish_listener);
            if (listener) listener();
        }
        video_completions.clear(); video_completion_index = 0;
    }
    void leave_fullscreen_video() {
        std::exception_ptr failure;
        try { drain_view_input(); } catch (...) { failure = std::current_exception(); }
        script.finish_fullscreen_video();
        sync_touch_hold_from_status();
        if (fullscreen_video) video->retire(*fullscreen_video);
        fullscreen_video.reset();
        fullscreen_video_presentation.reset();
        platform_movie.reset();
        platform_movie_source.reset();
        resumed_movie_offset = 0;
        try { replay_deferred_layers(); } catch (...) { if (!failure) failure = std::current_exception(); }
        try { change_wait(script.status() == 1); } catch (...) { if (!failure) failure = std::current_exception(); }
        if (failure) std::rethrow_exception(failure);
    }
    void advance_platform_movie(std::uint32_t now) {
        if (!platform_movie) return;
        const auto info = platform_movie->info();
        if (info.state == VideoState::completed) { leave_fullscreen_video(); return; }
        if (info.state != VideoState::failed) return;
        if (info.metadata.duration_us && info.media_time_us >= *info.metadata.duration_us) {
            leave_fullscreen_video();
            return;
        }
        platform_movie.reset();
        try {
            auto decoder = open_fullscreen_video_fallback(std::move(platform_movie_source),
                video_decode_limits, info.media_time_us);
            const auto meta = decoder->metadata();
            FullscreenVideoPresentation presentation(fullscreen_video_backend, meta.width, meta.height);
            fullscreen_video = video->start(std::move(decoder),
                {false, fullscreen_video_skip != VideoSkipPolicy::none, platform_movie_gain}, now);
            fullscreen_video_presentation = std::move(presentation);
            resumed_movie_offset = info.media_time_us;
        } catch (...) {
            const auto error = std::current_exception();
            leave_fullscreen_video();
            std::rethrow_exception(error);
        }
    }
    void advance_video(std::uint32_t now) {
        if (!video) return;
        collect_video();
        video->tick(now);
        deliver_video_completions();
        video_completions = video->pump_completions();
        std::optional<std::string> decoder_failure;
        std::exception_ptr cleanup_failure;
        const auto remember_cleanup_failure = [&] {
            if (!decoder_failure && !cleanup_failure) cleanup_failure = std::current_exception();
        };
        for (const auto& completion : video_completions) {
            if (completion.reason == VideoCompletionReason::failed && !decoder_failure && !cleanup_failure)
                decoder_failure = completion.error;
            if (!fullscreen_video || *fullscreen_video != completion.handle) continue;
            // A failed decoder is terminal for this modal owner too. Restore
            // its actual suspended caret and retire it before reporting errors;
            // another entry in this same consumed batch must not be discarded.
            try { leave_fullscreen_video(); }
            catch (...) { remember_cleanup_failure(); }
        }
        try { advance_platform_movie(now); } catch (...) { remember_cleanup_failure(); }
        if (cleanup_failure) std::rethrow_exception(cleanup_failure);
        if (decoder_failure) throw std::runtime_error("video decoder failed: " + *decoder_failure);
        deliver_video_completions();
    }
    DrawList fullscreen_video_frame(unsigned width, unsigned height, Color clear) {
        DrawList frame{width, height, clear, {}};
        if (fullscreen_video) {
            if (!fullscreen_video_presentation) throw std::logic_error("fullscreen video presentation owner is missing");
            const auto bounds = fullscreen_video_presentation->observe_viewport(width, height);
            if (bounds.width && bounds.height) if (const auto image = video->image(*fullscreen_video)) {
                DrawQuad quad; quad.image = image;
                quad.bounds = {double(bounds.x), double(bounds.y), double(bounds.width), double(bounds.height)};
                frame.commands.push_back(std::move(quad));
            }
        }
        validate_draw_list(frame, layer_scene_policy.render);
        return frame;
    }
    void apply_audio_system_variables() {
        // The existing strict Variables owner cannot contain an invalid full
        // key. Do not truncate a valid sound id to manufacture another lookup.
        const auto read_setting = [this](std::string_view key) -> std::optional<std::int32_t> {
            try { validate_variable_name(key); }
            catch (const std::invalid_argument&) { return std::nullopt; }
            const auto value = variables.peek(key);
            if (!value) return std::nullopt;
            if (const auto* integer = std::get_if<std::int32_t>(&*value)) return *integer;
            return detail::variant_string_integer(std::get<std::string>(*value));
        };
        if (const auto value = read_setting("s.bgmvol")) audio.set_default_base_gain(*value);
        if (const auto value = read_setting("s.sevol")) audio.set_named_base_gain(*value);
        (void)audio.refresh_named_system_gains([&](std::string_view id) {
            return read_setting("s.segain." + std::string(id));
        });
    }
    AudioMixResult mix_media(std::size_t frames) {
        if (video && frames > video_service_limits.max_mix_frames)
            throw std::length_error("video audio mix exceeds the configured frame budget");
        apply_audio_system_variables();
        auto mixed = audio.mix(frames);
        if (!video) return mixed;
        const auto movie = video->mix_audio(frames);
        for (std::size_t index = 0; index < movie.size(); ++index)
            mixed.stereo[index] = static_cast<std::int16_t>(std::clamp(
                int(mixed.stereo[index]) + int(movie[index]), -32768, 32767));
        return mixed;
    }
    void validate_animation_graph_resources(const OrdinaryPropertyBindings& bindings,
            const Scene& current,const Scene& next,const AnimationPhaseBatch* staged=nullptr) const {
        // Declared retained-future graph contract, independent of R's physical
        // peak for external old DrawLists, edited storage and retired aliases.
        // A frame's already materialized surface alias is enough: no sample,
        // resource load, clock, shader snapshot or Scene flatten is performed.
        std::array<const void*,LayerPropertyOwners::maximum_owners> backings{};
        std::size_t count=0,bytes=0;
        const auto charge=[&](const LayerSurfaceAlias& alias) {
            if (alias.availability!=LayerSurfaceAvailability::available) return;
            const auto identity=alias.source_owner ? alias.source_owner->pixel_backing_identity()
                : static_cast<const void*>(alias.image.get());
            const auto capacity=alias.source_owner ? alias.source_owner->pixel_bytes()
                : alias.image ? alias.image->pixels.capacity() : 0;
            if (!identity) throw std::logic_error("retained Animation frame has no actual pixel storage identity");
            if (std::find(backings.begin(),backings.begin()+count,identity)!=backings.begin()+count) return;
            if (count==backings.size() || count>=layer_scene_policy.render.max_textures
                || bytes>layer_scene_policy.render.max_texture_bytes
                || capacity>layer_scene_policy.render.max_texture_bytes-bytes)
                throw std::length_error("retained Animation graph exceeds its texture count/capacity budget");
            backings[count++]=identity;bytes+=capacity;
        };
        const auto check_property=[&](const LayerPropertyView& view) {
            if (!view.valid() || !layer_property_owners->owns(view))
                throw std::logic_error("retained Animation graph has an unavailable/foreign selected property");
            const auto animation=view.animation_state();
            if (!animation) return;
            auto value=animation->read();
            if (staged) for (const auto& update : *staged)
                if (update.owner==animation) {value=update.edit.candidate();break;}
            if (!value) throw std::logic_error("retained Animation graph has no candidate table");
            // The complete owning table participates, including inactive frames
            // and entries beyond a null marker. They still own their resources.
            for (const auto& entry : value->frames) if (entry.second) {
                if (!entry.second->owner)
                    throw std::logic_error("retained Animation frame lacks its actual layer owner");
                const auto frame=entry.second->owner->property(false);
                if (!frame.valid() || !layer_property_owners->owns(frame))
                    throw std::logic_error("retained Animation frame belongs to another property authority");
                charge(frame.surface());
            }
        };
        for (const auto& binding : bindings) {
            if (current.contains(binding.first)) check_property(binding.second.current());
            if (buffered_layers() && next.contains(binding.first)) check_property(binding.second.next_readonly());
        }
    }

    void validate_anime_ownership(const AnimeImages& images) const {
        std::set<const RgbaImage*> retained;
        std::size_t bytes = 0;
        for (const auto& track : images) for (const auto& frame : track.second) {
            if (!frame.second || !retained.insert(frame.second.get()).second) continue;
            const auto size = frame.second->pixels.capacity();
            if (retained.size() > layer_scene_policy.render.max_textures
                || size > layer_scene_policy.render.max_texture_bytes - bytes)
                throw std::length_error("retained anime image capacity exceeds the project render budget");
            bytes += size;
        }
    }
    void publish_edited_surface(const LayerPropertyView& receiver, const LayerPropertyView& distinct_next,
                                SurfaceSource source) {
        if(!layer_property_owners->owns(receiver))
            throw std::logic_error("pixel edit receiver belongs to a retired property authority");
        const bool has_next = distinct_next.valid() && !distinct_next.same_owner(receiver);
        if(has_next && !layer_property_owners->owns(distinct_next))
            throw std::logic_error("pixel edit NEXT receiver belongs to a retired property authority");
        auto value=prepare_layer_property_surface(receiver.snapshot(),source);
        std::optional<LayerPropertyValue> next_value;
        if(has_next) next_value=prepare_layer_property_surface(distinct_next.snapshot(),std::move(source));
        Scene current(layer_scene_policy),next(layer_scene_policy);
        current.copy_from(layer_scene);next.copy_from(pending_layer_scene);
        bool changed_current=false,changed_next=false;
        for(const auto& binding : layer_property_banks) {
            if(binding.second.current().same_owner(receiver) && current.contains(binding.first)) {
                update_bank_node(current,binding.first,value.node);changed_current=true;
            }
            if(buffered_layers() && next.contains(binding.first)) {
                if(binding.second.next_readonly().same_owner(receiver)) {
                    update_bank_node(next,binding.first,value.node);changed_next=true;
                } else if(has_next && binding.second.next_readonly().same_owner(distinct_next)) {
                    update_bank_node(next,binding.first,next_value->node);changed_next=true;
                }
            }
        }
        std::vector<LayerPropertyWrite> writes;
        writes.push_back({receiver,std::move(value)});
        if(has_next) writes.push_back({distinct_next,std::move(*next_value)});
        auto publication=prepare_ordinary_property_publication(std::move(writes));
        precheck_ordinary_property_publication(publication);
        commit_ordinary_property_publication(std::move(publication));
        if(changed_current)layer_scene.swap(current);
        if(changed_next){pending_layer_scene.swap(next);layer_publication_pending=true;}
    }
    LayerPixelEditResult edit_pixel_receiver(const LayerPropertyView& receiver,const LayerPropertyView& distinct_next,
        const ScriptTag& tag, LayerPixelEditReceiverKind kind = LayerPixelEditReceiverKind::ordinary) {
        if(!layer_property_owners->owns(receiver))
            throw std::logic_error("pixel edit receiver belongs to a retired property authority");
        if(distinct_next.valid() && !layer_property_owners->owns(distinct_next))
            throw std::logic_error("pixel edit NEXT receiver belongs to a retired property authority");
        const auto value=receiver.snapshot();
        if(value.node.kind!=SceneNodeKind::image)
            throw std::logic_error("pixel editing needs the actual Group SetSurface protocol; ordinary image conversion cannot substitute its receiver");
        auto source=value.surface.source_owner ? value.surface.source_owner : value.node.source_owner;
        const auto image=value.surface.image ? value.surface.image : value.node.image;
        if(!source && image)source=surface_cache().source_for_image(image);
        if(!source && (image || value.surface.availability==LayerSurfaceAvailability::unsupported))
            throw std::logic_error("pixel editing supplier has no supported adopted CPU Source owner");
        LayerPixelEditConsumer consumer;
        // Keep the actual wrapper/frame receiver alive independently of its
        // GetSurface supplier. The module owns manager preparation and finish.
        consumer.publish_source=[this,receiver,distinct_next](const SurfaceSource& edited) {
            publish_edited_surface(receiver,distinct_next,edited);
        };
        consumer.load_blend=[this](const LayerPixelEditRequest& request) {
            const auto key=magic_paths.resolve(script_path_utf8(request.file,request.string_charset));
            if(!key)throw std::invalid_argument("lyedit Blend resource alias is not registered");
            return surface_cache().load_source(*key,layer_image_limits);
        };
        return consume_layer_pixel_edit_source(surface_cache(),source,kind,tag,consumer,
            layer_image_limits.image,layer_pixel_edit_render_limits(layer_image_limits.image));
    }
    LayerPixelEditResult consume_layer_pixel_edit(const ScriptTag& tag) {
        require_input_owner();
        if(editing_layer_state || loading_asb_program || reading_script_resource || scene_transition)
            throw std::logic_error("pixel edit during layer/resource/loading/transition preparation is unsupported");
        const auto missing_target=[]()->LayerPixelEditResult {
            // Fixed Rev3294 CommandLyedit missing-wrapper String, 0x37665f.
            return {"\x8e\x77\x92\xe8\x82\xb3\x82\xea\x82\xbd\x83\x8c\x83\x43\x83\x84\x81\x5b\x82\xaa\x8c\xa9\x82\xc2\x82\xa9\x82\xe8\x82\xdc\x82\xb9\x82\xf1\x81\x42"};
        };
        const auto name=tag.parameters.find("id");
        if(name==tag.parameters.end())return missing_target();
        // Rev3294 GetChild selects the NEXT name tree, GetSurface reads CURRENT,
        // and CLayerSet::SetSurface updates CURRENT plus any distinct forked NEXT.
        const auto target=layers.lookup(c_string_prefix(name->second));
        if(!target)return missing_target();
        if(message_roots.count(target->id)||sliders.count(target->id)||backlog_roots.count(target->id)
            ||video_layers.count(target->id))
            throw std::logic_error("this subtype's native source receiver is not expressed by pixel editing");
        const auto receiver=ordinary_property_view(target->id,false);
        const auto next_receiver=buffered_layers() ? ordinary_property_view(target->id,true) : LayerPropertyView{};
        struct Guard{bool& flag;explicit Guard(bool& v):flag(v){flag=true;}~Guard(){flag=false;}}guard(editing_layer_state);
        const auto ordinary=layer_property_banks.find(target->id);
        if(ordinary!=layer_property_banks.end() && ordinary->second.producer()==OrdinaryLayerProducer::plain_group) {
            activate_actual_group_graph(target->id);
            return edit_actual_group_receiver(layer_property_banks.at(target->id).actual_group(),tag);
        }
        if(const auto animation=receiver.animation_state()) {
            // RefFrames enumerates the actual owning table in ascending order.
            // A null/non-layer marker stops with empty success. First error
            // stops later frames; earlier actual receiver effects persist.
            const auto frames=animation->read();
            for(const auto& entry : frames->frames) {
                if(!entry.second || !entry.second->owner)return {};
                auto result=edit_pixel_receiver(entry.second->owner->property(false),
                    entry.second->owner->property(true),tag,
                    LayerPixelEditReceiverKind::animation_frame);
                if(!result.ok())return result;
            }
            return {};
        }
        return edit_pixel_receiver(receiver,next_receiver,tag);
    }
    std::shared_ptr<const AnimeFrame> prepare_animation_entry(const LayerAnimationRequest& request) {
        if (!request.frame_properties) return {};
        auto object = make_animation_frame(*request.frame_properties);
        if (!object || !object->property(false).valid()
            || !layer_property_owners->owns(object->property(false)))
            throw std::logic_error("Animation frame factory did not return an actual same-authority child");
        auto frame = std::make_shared<AnimeFrame>();
        frame->owner = std::move(object);
        return frame;
    }
    void remember_animation_append(SceneNodeId target) noexcept {
        if (!script_frame || !script_stepping || !buffered_layers() || scene_transition
            || homing_glyph || active_glyph_homing || has_actual_group_domain()) return;
        const auto revision = LayerAnimationState::metadata_growth_revision();
        auto stage = ordinary_event_key();
        if (stage.cacheable() && revision != std::numeric_limits<std::uint64_t>::max())
            animation_append_admission = AnimationAppendAdmission{target, std::move(stage), revision};
    }
    bool append_unselected_animation_entry(const LayerAnimationRequest& request) {
        const auto admission = std::exchange(animation_append_admission, std::nullopt);
        if (!admission || request.mode == AnimeMode::init || !request.time_ms
            || !admission->stage.same_as(ordinary_event_key())
            || admission->animation_revision != LayerAnimationState::metadata_growth_revision())
            return false;
        const auto layer = layers.lookup(request.layer);
        if (!layer || layer->id != admission->target) return false;
        const auto binding = layer_property_banks.find(layer->id);
        if (binding == layer_property_banks.end() || !binding->second.distinct()) return false;
        const auto animation = binding->second.next_readonly().animation_state();
        if (!animation || request.time_ms <= animation->read()->frame_time_ms) return false;
        // This NEXT owner and its selected draw frame already passed full
        // preparation in this Execute pass. A later key changes the owning
        // table only. The new frame still needs local creation and complete
        // admission into the retained animation resource budget.
        (void)writable_ordinary_next(layer->id);
        auto frame = prepare_animation_entry(request);
        AnimationPhaseBatch publication;
        publication.push_back({animation, animation->prepare_add(request.time_ms, std::move(frame))});
        prepare_animation_retirement(publication);
        validate_animation_graph_resources(layer_property_banks, layer_scene, pending_layer_scene, &publication);
        precheck_animation_publication(publication);
        commit_animation_publication(std::move(publication));
        layer_publication_pending = true;
        collect_message_roots();
        remember_animation_append(layer->id);
        return true;
    }
    bool consume_anime(const ScriptTag& tag) {
        require_input_owner();
        if (editing_layer_state || loading_asb_program || debug_skip_target)
            throw std::logic_error("anime preparation/loading/debug-skip substitution is unsupported");
        struct Guard { bool& active; explicit Guard(bool& value):active(value){active=true;} ~Guard(){active=false;} } guard(editing_layer_state);
        const auto request=prepare_layer_animation_request(tag);
        if (homing_glyph) for (const auto& binding : layer_property_banks)
            if (homing_glyph->scene.contains(binding.first) && has_bound_animation(binding.first))
                throw std::logic_error("held homing Animation requires its captured actual property binding");
        if (append_unselected_animation_entry(request)) return true;
        auto tree=layers;
        auto events=buffered_layers() ? pending_layer_events : native_layer_events;
        auto states=buffered_layers() ? pending_layer_interactions : layer_interactions;
        auto bindings=layer_property_banks;
        auto forked=forked_layer_states;
        Scene scene(layer_scene_policy);
        scene.copy_from(buffered_layers() ? pending_layer_scene : layer_scene);
        if (buffered_layers()) refresh_unforked_layers(scene,events,states,tree);
        SceneNodeId target=scene_root;
        std::vector<SceneNodeId> removed;
        std::vector<LayerPropertyView> old_properties;
        LayerPropertyView selected;
        std::shared_ptr<LayerAnimationState> animation;
        if (request.mode==AnimeMode::init) {
            auto erased=tree.stage_erase(request.layer);
            auto replaced=tree.stage_replace_if_reachable(request.layer);
            if (replaced.outcome==LayerTreeReplaceOutcome::blocked_parent)
                throw std::logic_error("Animation creation under a wrapped ancestor is unsupported");
            auto changes=std::move(replaced.changes);
            changes.remove_roots=std::move(erased.remove_roots);
            changes.removed_ids=std::move(erased.removed_ids);
            target=changes.leaf_id;
            removed=changes.removed_ids;
            events.erase_nodes(removed);
            for (const auto id : removed) states.erase(id);
            std::vector<SceneNewNode> created;
            created.reserve(changes.created.size());
            for (const auto& entry : changes.created) {
                SceneNode node;
                node.properties.z=entry.sibling;
                node.properties.sibling_name=entry.sibling_name;
                node.properties.sibling_kind=entry.sibling_kind;
                auto value=ordinary_property_value(node,LayerInteraction{},{});
                if (entry.id==target) {
                    animation=std::make_shared<LayerAnimationState>();
                    value.animation_state=animation;
                }
                if (bindings.count(entry.id)) throw std::logic_error("duplicate animation property installation identity");
                const auto owner=layer_property_owners->create(std::move(value));
                if (!events.bind(entry.id,owner.event_state()))
                    throw std::length_error("Animation actual event/property binding was refused");
                bindings.emplace(entry.id,ActualLayerBinding(LayerPropertyBanks(owner,!buffered_layers()),
                    entry.kind==LayerTreeKind::group?OrdinaryLayerProducer::plain_group:OrdinaryLayerProducer::coordinator,
                    entry.name.substr(entry.name.rfind('.')==std::string::npos?0:entry.name.rfind('.')+1)));
                states.emplace(entry.id,LayerInteraction{});
                if (entry.id==target) selected=owner;
                created.push_back({entry.id,std::move(node),entry.parent});
            }
            auto edit=scene.stage_edit(changes.remove_roots,std::move(created));
            if (!scene.commit_edit(std::move(edit))) throw std::logic_error("Animation graph candidate became stale");
        } else {
            const auto layer=tree.lookup(request.layer);
            if (!layer || !has_bound_animation(layer->id)) {
                if (native_command_returns()) return false;
                throw std::invalid_argument("anime add/end requires an initialized actual Animation owner");
            }
            target=layer->id;
            // LIVE next selection happens before any fallible property copy.
            // A copythrow retains the missing bank selection as in lyprop.
            selected=buffered_layers() ? writable_ordinary_next(target) : ordinary_property_view(target);
            bindings=layer_property_banks;
            animation=selected.animation_state();
            if (!animation) {
                if (native_command_returns()) return false;
                throw std::logic_error("selected next object is not an Animation");
            }
            const auto value=selected.snapshot();
            update_bank_node(scene,target,value.node);
            auto& state=states.at(target);
            state.transform=value.transform;state.shader=value.shader;
            state.color_multiply=static_cast<std::int32_t>(value.color_multiply);
            if (!events.bind(target,selected.event_state()))
                throw std::logic_error("Animation next Scene could not bind its actual copied holder");
        }
        auto frame = prepare_animation_entry(request);
        AnimationPhaseBatch publication;
        if (request.mode==AnimeMode::init) {
            // This new cell is not publicly bound until the final joint commit.
            // Init and optional SetRepeat retain their distinct native order.
            auto init=animation->prepare_init(std::move(frame));
            if (!animation->commit(std::move(init))) throw std::logic_error("fresh Animation Init became stale");
            init.retire();
            if (request.repeat) {
                auto repeat=animation->prepare_repeat(*request.repeat);
                if (!animation->commit(std::move(repeat))) throw std::logic_error("fresh Animation repeat became stale");
                repeat.retire();
            }
        } else if (request.time_ms) {
            publication.push_back({animation,animation->prepare_add(request.time_ms,std::move(frame))});
        }
        // Native Add(0) changes no frame-table value. Its actual frame creation
        // and wrapper selection above remain observable producer side effects.
        prepare_animation_retirement(publication);
        auto selection=animation->read();
        if (!publication.empty()) selection=publication.front().edit.candidate();
        auto node=scene.node(target);
        node.logical_envelope=logical_surface_envelope(SceneLogicalEnvelopeKind::anime_key0,
            bound_animation_key0_dimensions(*selection));
        scene.update(target,std::move(node));
        std::vector<LayerPropertyWrite> writes;
        append_ordinary_property_write(writes,selected,scene.node(target),states.at(target),events,target);
        prune_ordinary_property_bindings(bindings,buffered_layers() ? layer_scene : scene,scene,old_properties);
        validate_animation_graph_resources(bindings,buffered_layers() ? layer_scene : scene,scene,&publication);
        auto domain=prepare_actual_domain(bindings,buffered_layers()?layer_scene:scene,scene,
            buffered_layers()?native_layer_events:events,events);
        auto property_publication=prepare_ordinary_property_publication(std::move(writes),std::move(old_properties),std::move(domain));
        auto event_publication=prepare_event_publication({&events});
        if (buffered_layers() && bindings.at(target).distinct()) forked.insert(target);
        // Validate the selected candidate frame through the same Scene incoming
        // context and budgets. No frame property targets are cloned here.
        Scene preflight(layer_scene_policy);preflight.copy_from(scene);
        SceneAttachments attachments;
        append_animation_attachments_from_bindings(attachments,preflight,bindings,buffered_layers(),&publication);
        // The 1x1 validation viewport can still contain full-size intermediate
        // passes. Use Display's configured backend, without retaining candidate
        // pixels in its cache or publishing live Surface outputs.
        preflight.preflight(1,1,{0,0,0,0},{},{},attachments,current_raster_cache.get(),
            std::dynamic_pointer_cast<SceneIntermediateRenderer>(rebuild_options.layer_gpu_renderer));
        precheck_ordinary_property_publication(property_publication);
        precheck_animation_publication(publication);
        // prepare_event_publication has its own all-holder revision/peak gate;
        // main keeps the existing joint precheck immediately before this block.
        commit_ordinary_property_publication(std::move(property_publication));
        commit_event_publication(std::move(event_publication));
        commit_animation_publication(std::move(publication));
        if (buffered_layers()) {
            pending_layer_scene.swap(scene);pending_layer_events.swap(events);
            pending_layer_interactions.swap(states);layer_publication_pending=true;
            publish_ordinary_forks(forked);
        } else {
            layer_scene.swap(scene);native_layer_events.swap(events);layer_interactions.swap(states);
            layer_input.erase_nodes(removed);
        }
        layers.swap(tree);publish_ordinary_bindings(bindings);
        collect_message_roots();
        remember_animation_append(target);
        return true;
    }
    void advance_anime(std::uint32_t now) {
        if (!has_bound_animations()) return;
        if (homing_glyph) for (const auto& binding : layer_property_banks)
            if (homing_glyph->scene.contains(binding.first) && has_bound_animation(binding.first))
                throw std::logic_error("held homing Animation requires its captured actual property binding");
        AnimationPhaseBatch staged;
        append_animation_phase(staged,layer_scene,layer_interactions,false,now,LayerAnimationPhase::execute);
        // No Animation clock or selection was staged for this scene.
        if (staged.empty()) return;
        prepare_animation_retirement(staged);
        const auto renderer = std::dynamic_pointer_cast<SceneIntermediateRenderer>(rebuild_options.layer_gpu_renderer);
        const bool include_message = current_raster_cache && current_raster_cache->stats().entries
            && renderer && renderer->allows_exact_preflight_reuse() && screen_dimensions
            && std::all_of(message_roots.begin(), message_roots.end(), [&](const auto& root) {
                return (!layer_scene.contains(root.first) && !(homing_glyph && homing_glyph->scene.contains(root.first)))
                    || text_layers.owner_ready_for_draw(root.second);
            });
        const auto shader_scene = include_message ? resolved_layer_shaders(layer_scene, &layer_interactions) : nullptr;
        const auto& source = shader_scene ? *shader_scene : layer_scene;
        const bool borrowed = source.admit_borrowed_preflight();
        std::optional<Scene> copy;
        if (!borrowed) {
            copy.emplace(layer_scene_policy);
            copy->copy_from(source);
        }
        const auto& scene = copy ? *copy : source;
        FrameSceneContent content;
        if (include_message) {
            const auto width = static_cast<unsigned>(screen_dimensions->width);
            const auto height = static_cast<unsigned>(screen_dimensions->height);
            content = message_content(scene, width, height, false, false, &staged);
        } else {
            append_animation_attachments(content.attachments, scene, false, &staged);
        }
        scene.preflight(1, 1, {0,0,0,0}, content.quads, {}, content.attachments,
                        current_raster_cache.get(), renderer, borrowed);
        precheck_animation_publication(staged);
        commit_animation_publication(std::move(staged));
    }
    std::shared_ptr<LayerOwnedChild> make_animation_frame(const ScriptTag& source) {
        // A real CPU frame child, constructed from the existing bounded image,
        // mask/shader and scalar property pipeline. No GPU/reset service is
        // inferred. Its property identity belongs to the same Runtime factory.
        auto frame=source;frame.name="lyc";frame.parameters.insert_or_assign("id","0");
        // CommandAnime consumes its mask before general property setup.
        const auto native_mask=frame.parameters.find("mask");
        std::optional<std::string> mask_path;
        if (native_mask!=frame.parameters.end()) { mask_path=native_mask->second;frame.parameters.erase(native_mask); }
        auto image_request=frame;
        for (auto field=image_request.parameters.begin();field!=image_request.parameters.end();)
            if (field->first!="id" && field->first!="file") field=image_request.parameters.erase(field);
            else ++field;
        auto prepared=prepare_lyc_shared_image(image_request,layer_reader(image_request.string_charset),
            layer_image_limits.image,debug_skip_target!=0);
        if(prepared.node.kind!=SceneNodeKind::image || !prepared.node.image)
            throw std::logic_error("animation CPU frame requires an actual image source");
        const auto source_owner=surface_cache().source_for_image(prepared.node.image);
        if(!source_owner)throw std::logic_error("animation image has no adopted actual source owner");
        LayerPropertyValue surface;surface.node=prepared.node;
        prepared.node=prepare_layer_property_surface(std::move(surface),source_owner).node;
        Scene scene(layer_scene_policy);LayerTree tree(layers.limits());
        LayerEventRegistry events;LayerInteractionStates states;
        OrdinaryPropertyBindings bindings;SceneNodeId id=0;
        if(!install_prepared_layer(frame,std::move(prepared),scene,events,tree,states,&id,nullptr,false,&bindings))
            throw std::logic_error("animation frame was not installed into its actual local owner");
        if (mask_path) {
            const auto loaded=layer_mask(*mask_path,frame.string_charset);
            if (loaded.kind==OrdinaryMaskLoadKind::alpha8 || loaded.kind==OrdinaryMaskLoadKind::missing)
                (void)scene.set_ordinary_mask(id,loaded.mask);
            else if (loaded.kind!=OrdinaryMaskLoadKind::other_format)
                throw std::logic_error("unknown Animation ordinary mask result");
        }
        auto properties=frame;properties.name="lyprop";
        configure_layer_candidate_properties(properties,scene,events,tree,states,nullptr,true);
        auto frame_node=scene.node(id);
        assign_layer_transform(frame_node,states.at(id).transform);
        scene.update(id,std::move(frame_node));
        const auto owner=bindings.at(id).current();
        std::vector<LayerPropertyWrite> writes;
        append_ordinary_property_write(writes,owner,scene.node(id),states.at(id),events,id);
        auto property_publication=prepare_ordinary_property_publication(std::move(writes));
        auto event_publication=prepare_event_publication({&events});
        precheck_ordinary_property_publication(property_publication);
        commit_ordinary_property_publication(std::move(property_publication));
        commit_event_publication(std::move(event_publication));
        const auto& input = states.at(id);
        LayerLeafInteraction frame_input{input.threshold,input.drag_area,
            input.surface_width,input.surface_height,input.filled_alpha};
        return std::make_shared<LayerPropertyChild>(bindings.at(id).bank_aliases(),frame_input);
    }
#include "runtime_ordinary_slot_graph.inc"
    void require_canonical_slot_group(SceneNodeId id,const ActualLayerBinding& binding) const {
        const auto group=binding.actual_group();
        if(!group || !actual_factory || binding.producer()!=OrdinaryLayerProducer::plain_group)
            throw std::logic_error("slot Group recipe requires its real ordinary factory producer");
        actual_factory->qualify(binding);
        const auto metadata=group->metadata();
        if(metadata.wrapped || metadata.charset!=static_cast<std::uint32_t>(script_charset)
            || metadata.intermediate_enabled || !binding.deep_domain())
            throw std::logic_error("slot Group wrapped/charset/render-mode lacks a canonical reconstructible recipe");
        for(const auto* alias:{&metadata.current_intermediate,&metadata.next_intermediate})
            if(alias->image || alias->source_owner || alias->availability==LayerSurfaceAvailability::available)
                throw std::logic_error("slot Group recipe cannot archive an actual warm intermediate");
        for(bool pending:{false,true}) {
            if(pending && !buffered_layers()) continue;
            const auto& scene=pending?pending_layer_scene:layer_scene;
            if(!scene.contains(id)) continue;
            if(scene.node(id).intermediate.enabled)
                throw std::logic_error("slot Group cold intermediate mode is not preserved by membership-only recipe");
            const auto& events=pending?pending_layer_events:native_layer_events;
            const auto property=pending?binding.next_readonly():binding.current();
            const auto* value=property.value_readonly();
            if(!value || value->group_backlink.lock()!=group || value->node.kind!=SceneNodeKind::group
                || value->animation_state || value->node.source_owner || value->surface.source_owner || value->cache.source_owner
                || events.holder(id)!=value->event_state)
                throw std::logic_error("slot Group requires a canonical primary self property/event graph");
            const auto& tree=pending?layers:visible_layer_tree();
            const auto found=std::find_if(tree.entries().begin(),tree.entries().end(),
                [&](const auto& entry){return entry.second.id==id;});
            if(found==tree.entries().end() || found->second.kind!=LayerTreeKind::group || scene.node(id).kind!=SceneNodeKind::group)
                throw std::logic_error("actual Group slot key lacks its true group construction/tree value contract");
            const auto children=scene.children(id);const auto& members=group->named_children(pending);
            if(children.size()!=members.size())throw std::logic_error("actual slot Group membership differs from its installed topology");
            for(const auto child:children) {
                const auto owned=layer_property_banks.find(child);
                if(owned==layer_property_banks.end() || !actual_factory->owns(owned->second))
                    throw std::logic_error("slot Group child lacks its actual ordinary factory owner");
                const auto member=members.find(owned->second.member_key());
                if(member==members.end() || member->second->identity()!=owned->second.actual_identity())
                    throw std::logic_error("slot Group recipe child is not the SAME actual member");
            }
        }
        if(binding.current_only() && &group->named_children(false)!=&group->named_children(true))
            throw std::logic_error("current-only Group cannot archive distinct membership containers");
    }
    void restore_canonical_slot_groups(const std::map<SceneNodeId,bool>& recipe,std::size_t available) {
        if(recipe.empty())return; // Legacy wire / explicit empty v6 keeps the old coordinator.
        const auto previous=actual_preparation_limit;actual_preparation_limit=std::min(previous,available);
        struct RestoreCredit {std::size_t& target;std::size_t previous;~RestoreCredit(){target=previous;}} guard{actual_preparation_limit,previous};
        // This is an explicit wire producer, not subtype guessing on a read.
        // Exactly validated LayerTree construction kinds/keys and Scene values
        // annotate the importer before true factory registrations are allocated.
        for(auto& binding:layer_property_banks) {
            const auto* entry=static_cast<const LayerTreeEntry*>(nullptr);
            for(const auto* tree:std::array<const LayerTree*,2>{&visible_layer_tree(),&layers})for(const auto& row:tree->entries())if(row.second.id==binding.first) {
                if(entry && (entry->kind!=row.second.kind || entry->name!=row.second.name))
                    throw std::logic_error("slot construction record differs between selected banks");
                entry=&row.second;
            }
            if(!entry)continue;
            const auto current=binding.second.current().value_readonly();
            const auto next=binding.second.next_readonly().value_readonly();
            if(!current || !next || current->node.kind!=next->node.kind)
                throw std::logic_error("slot ordinary primary banks disagree on construction kind");
            auto producer=OrdinaryLayerProducer::coordinator;
            if(entry->kind==LayerTreeKind::group && current->node.kind==SceneNodeKind::group && recipe.count(binding.first))
                producer=OrdinaryLayerProducer::plain_group;
            else if(entry->kind==LayerTreeKind::wrapped
                && (current->node.kind==SceneNodeKind::image || current->node.kind==SceneNodeKind::solid))
                producer=OrdinaryLayerProducer::image_solid;
            binding.second.set_producer(producer,entry->name.substr(entry->name.rfind('.')==std::string::npos?0:entry->name.rfind('.')+1));
        }
        auto bindings=layer_property_banks;auto first=native_layer_events,second=pending_layer_events;
        auto domain=prepare_actual_domain(bindings,layer_scene,pending_layer_scene,first,second,scene_root,true,&recipe);
        auto properties=prepare_ordinary_property_publication({}, {},std::move(domain));
        auto events=prepare_event_publication({&first,buffered_layers()?&second:nullptr});
        precheck_ordinary_property_publication(properties);
        commit_ordinary_property_publication(std::move(properties));commit_event_publication(std::move(events));
        publish_ordinary_bindings(bindings);native_layer_events.swap(first);
        if(buffered_layers())pending_layer_events.swap(second);
        for(const auto& row:recipe)require_canonical_slot_group(row.first,layer_property_banks.at(row.first));
    }
    std::pair<OrdinaryLayerProducer,std::string> restored_ordinary_producer(SceneNodeId id,const SceneNode& node) const {
        const LayerTreeEntry* birth=nullptr;
        for(const auto* tree:std::array<const LayerTree*,2>{&visible_layer_tree(),&layers})for(const auto& item:tree->entries())if(item.second.id==id) {
            if(birth && (birth->kind!=item.second.kind || birth->name!=item.second.name))
                throw std::logic_error("decoded ordinary construction kinds/keys disagree between banks");
            birth=&item.second;
        }
        if(!birth)return {OrdinaryLayerProducer::coordinator,{}};
        const auto key=birth->name.substr(birth->name.rfind('.')==std::string::npos?0:birth->name.rfind('.')+1);
        if(birth->kind==LayerTreeKind::group && node.kind==SceneNodeKind::group)
            return {OrdinaryLayerProducer::plain_group,key};
        if(birth->kind==LayerTreeKind::wrapped && (node.kind==SceneNodeKind::image || node.kind==SceneNodeKind::solid))
            return {OrdinaryLayerProducer::image_solid,key};
        return {OrdinaryLayerProducer::coordinator,key};
    }
    LayerPropertyView restore_ordinary_property_cell(LayerPropertyValue value) {
        if(value.node.kind==SceneNodeKind::emote_pending)
            return layer_property_owners->create_restored_emote_placeholder(std::move(value));
        return layer_property_owners->create(std::move(value));
    }
    void rebuild_ordinary_property_bindings() {
        if (!hide_drag_latches.empty() || !retired_hide_drag_latches.empty())
            throw std::logic_error("property reconstruction cannot carry a temporary drag owner without its cell catalogue");
        if (!layer_property_banks.empty())
            throw std::logic_error("property reconstruction requires an isolated empty binding table");
        OrdinaryPropertyBindings rebuilt;
        const auto ordinary=[&](SceneNodeId id) {
            return !message_roots.count(id) && !sliders.count(id) && !backlog_roots.count(id)
                && !anime.contains(id) && !video_layers.count(id);
        };
        for (const auto& item:layer_interactions) if (ordinary(item.first) && layer_scene.contains(item.first)) {
            const auto holder=native_layer_events.holder(item.first);
            if (!holder) throw std::logic_error("restored current Scene has no decoded event holder");
            auto owner=restore_ordinary_property_cell(ordinary_property_value(layer_scene.node(item.first),item.second,holder));
            const auto birth=restored_ordinary_producer(item.first,layer_scene.node(item.first));
            rebuilt.emplace(item.first,ActualLayerBinding(LayerPropertyBanks(owner,!buffered_layers()),birth.first,birth.second));
        }
        std::vector<LayerPropertyWrite> writes;
        for (const auto& item:pending_layer_interactions) if (ordinary(item.first) && pending_layer_scene.contains(item.first)) {
            const auto id=item.first;
            const auto pending_holder=pending_layer_events.holder(id);
            if (!pending_holder) throw std::logic_error("restored next Scene has no decoded event holder");
            auto bound=rebuilt.find(id);
            if (bound==rebuilt.end()) {
                auto owner=restore_ordinary_property_cell(ordinary_property_value(pending_layer_scene.node(id),item.second,pending_holder));
                const auto birth=restored_ordinary_producer(id,pending_layer_scene.node(id));
                rebuilt.emplace(id,ActualLayerBinding(LayerPropertyBanks(owner,!buffered_layers()),birth.first,birth.second));
            } else if (forked_layer_states.count(id)) {
                if (!buffered_layers()) throw std::logic_error("current-only property restore cannot select distinct banks");
                auto owner=bound->second.next_writable(*layer_property_owners);
                // This is the one Property copy. Rebind uses the actual cloned
                // holder; decoded callback descriptors are leased, not recloned.
                auto state=owner.event_state()->prepare(*pending_holder->read());
                if (!owner.event_state()->commit(std::move(state)))
                    throw std::logic_error("isolated restored event holder became stale");
                state.retire(); // decoded tags only: generic callbacks are refused by slot admission
                if (!pending_layer_events.bind(id,owner.event_state()))
                    throw std::logic_error("restored next property holder binding was refused");
                append_ordinary_property_write(writes,owner,pending_layer_scene.node(id),item.second,pending_layer_events,id);
            } else if (!pending_layer_events.share_node_from(id,native_layer_events))
                throw std::logic_error("restored unforked property event alias was refused");
        }
        auto properties=prepare_ordinary_property_publication(std::move(writes));
        precheck_ordinary_property_publication(properties);
        commit_ordinary_property_publication(std::move(properties));
        publish_ordinary_bindings(rebuilt);
    }
    bool prepare_local_display_fields(const ScriptTag& tag,const LayerTreeEntry& target,
            const SceneNode& placement,LayerInteraction& state,bool rebind,bool strip_fields,
            Scene::PendingVisualFields fields,SceneNode& node) {
        if (node.logical_envelope || node.shader || node.ordinary_mask) return false;
        if (fields.crop && node.kind!=SceneNodeKind::image) return false;
        if (rebind) {
            auto before=placement;
            before.matrix_cache=node.matrix_cache;
            before.ordinary_cache=node.ordinary_cache;
            before.ordinary_mask_transition=node.ordinary_mask_transition;
            if (!detail::same_scene_node_state(before,node) || before.surface_layer_use!=node.surface_layer_use)
                return false;
        }
        LayerCommands properties(pending_layer_scene,{}, {},true);
        properties.bind(target.name,target.id);
        // Runtime owns percentage/anchor transforms. LayerCommands receives
        // exactly the display fields it would receive in the complete edit.
        std::optional<ScriptTag> display;
        if (strip_fields) {
            display=tag;
            for (auto field=display->parameters.begin(); field!=display->parameters.end();) {
                const auto& key=field->first;
                if (key=="left" || key=="top" || key=="clickablethreshold" || layer_ignored_creation_field(key))
                    field=display->parameters.erase(field);
                else ++field;
            }
        }
        auto prepared=properties.prepare(display?*display:tag);
        if (!node.properties.visible && prepared.properties.visible
            && (rebind || pending_layer_events.needs_visibility_seed(target.id,false,true))) {
            // Revealing a retained rollout listener samples real hit geometry.
            // Its history, including a disabled listener's, belongs to that edit.
            return false;
        }
        if (const auto alpha=tag.parameters.find("alpha");alpha!=tag.parameters.end()) {
            const auto fade=validated_layer_fade_alpha(alpha->second);
            if (!fields.opacity && (!detail::same_scene_double(prepared.properties.opacity,node.properties.opacity)
                || !detail::same_scene_double(fade,state.fade_alpha)
                || (layer_scene.contains(target.id) &&
                    !detail::same_scene_double(fade,layer_interactions.at(target.id).fade_alpha))))
                return false;
            state.fade_alpha=fade;
        }
        node=std::move(prepared);
        return true;
    }
    bool edit_ordinary_visual_property(const ScriptTag& tag,const LayerTreeEntry& target,
                                const LayerPropertyView& owner) {
        const auto axes=tag.parameters.count("left")+tag.parameters.count("top");
        const auto id=target.id;
        const auto supplied=tag.parameters.size()-1; // The caller resolved id before selecting NEXT.
        const auto alpha=tag.parameters.count("alpha");
        const bool crop=tag.parameters.count("clip") != 0;
        const bool visibility=tag.parameters.count("visible") != 0;
        const bool threshold=tag.parameters.count("clickablethreshold") != 0;
        const bool has_current=layer_scene.contains(id);
        const bool native_leaf=native_command_returns() && target.kind==LayerTreeKind::wrapped;
        const bool leaf_alpha=native_leaf && alpha && supplied==alpha+threshold;
        const bool existing_edit=(crop && supplied==1+axes+alpha) || (visibility && supplied==1+axes)
            || (threshold && supplied==1) || supplied==axes || leaf_alpha;
        const bool fresh_leaf=native_leaf && !has_current;
        const bool parent_placement=native_command_returns() && !has_current
            && target.kind==LayerTreeKind::group && axes==2 && supplied==4
            && tag.parameters.count("anchorx") && tag.parameters.count("anchory");
        // The creation wrapper can follow lyc immediately with crop, opacity,
        // placement and threshold in one tag. These setters own one NEXT leaf.
        if (!existing_edit && !parent_placement && (!fresh_leaf || !(axes || crop || visibility || alpha || threshold)
                || !std::all_of(tag.parameters.begin(), tag.parameters.end(),
                [](const auto& item) {
                    const auto& key=item.first;
                    return key=="id" || key=="left" || key=="top" || key=="clip" || key=="alpha"
                        || key=="visible" || key=="clickablethreshold" || layer_ignored_creation_field(key);
                }))) return false;
        if (threshold && target.kind!=LayerTreeKind::wrapped) return false;
        const Scene::PendingVisualFields fields{crop, visibility, leaf_alpha || (fresh_leaf && alpha!=0)};
        const auto& binding=layer_property_banks.at(id);
        if (binding.current_only() || binding.deep_domain() || binding.actual_group()
            || binding.producer()==OrdinaryLayerProducer::coordinator || binding.actual_emote()
            || sliders.count(id) || backlog_roots.count(id) || video_layers.count(id)
            || anime_images.count(id) || homing_glyph) return false;
        const auto* selected=owner.value_readonly();
        if (!selected || selected->animation_state || selected->emote_surface) return false;
        const auto retained=pending_layer_events.holder(id);
        const auto destination=owner.event_state();
        if (!retained || !destination || retained->mutation_active() || destination->mutation_active()) return false;

        const bool rebind=retained!=destination;
        auto& pending=pending_layer_interactions.at(id);
        auto state=rebind && has_current?layer_interactions.at(id):pending;
        const auto& placement=pending_layer_scene.node_readonly(id);
        auto node=rebind?selected->node:placement;
        if (rebind) {
            state.transform=selected->transform;
            state.shader=selected->shader;
            state.color_multiply=static_cast<std::int32_t>(selected->color_multiply);
            node.properties.z=placement.properties.z;
            node.properties.sibling_name=placement.properties.sibling_name;
            node.properties.sibling_kind=placement.properties.sibling_kind;
            node.intermediate_allocation=placement.intermediate_allocation;
        }
        if (!detail::same_scene_double(target.anchor.x,state.transform.anchor.x)
            || !detail::same_scene_double(target.anchor.y,state.transform.anchor.y)) return false;
        if ((fresh_leaf || leaf_alpha || parent_placement) && state.shader.binding) return false;
        std::optional<LayerTree> anchored_tree;
        if (axes) {
            const auto old_position=state.transform.position;
            state.transform=prepare_layer_transform(tag,state.transform);
            if (parent_placement) {
                // The current tree can still be retained by a host snapshot. Prepare
                // the path edit before publishing the property or descendant geometry.
                anchored_tree.emplace(layers);
                anchored_tree->set_anchor(id,state.transform.anchor);
            }
            // Both native setters compare binary32 values before storing, including
            // a repeated zero with the opposite sign. The first writable fork above
            // is still required even when both comparisons are equal.
            if (state.transform.position.x==old_position.x) state.transform.position.x=old_position.x;
            if (state.transform.position.y==old_position.y) state.transform.position.y=old_position.y;
        }
        // CURRENT keeps its displayed opacity. The wrapper's restore alpha
        // and click threshold are shared with NEXT and publish together.
        auto* current_interaction=has_current && (threshold || fields.opacity)
            ? &layer_interactions.at(id) : nullptr;
        if (threshold)
            state.threshold=static_cast<std::uint32_t>(lifecycle_int32_prefix(tag.parameters.at("clickablethreshold")));
        if ((crop || visibility || alpha) && !prepare_local_display_fields(
                tag,target,placement,state,rebind,axes!=0 || threshold || !existing_edit,fields,node)) return false;
        if (axes) {
            require_runtime_effect_source(node);
            assign_layer_transform(node,state.transform);
        }
        node.matrix_cache=selected->node.matrix_cache;
        node.ordinary_cache=selected->node.ordinary_cache;
        node.ordinary_mask_transition=selected->node.ordinary_mask_transition;
        // Prepare the first-fork marker without modifying the live set. A
        // failed property copy retains the native GetNextWritable selection.
        std::set<SceneNodeId> added;
        if (binding.distinct() && !forked_layer_states.count(id)) added.insert(id);
        return pending_layer_scene.try_pending_visual_edit(id,node,fields,[&] {
            auto value=ordinary_property_value(node,state,destination,owner);
            auto publication=prepare_ordinary_property_publication({{owner,std::move(value)}});
            precheck_ordinary_property_publication(publication);
            if (rebind && !pending_layer_events.bind_position_owner(id,destination))
                throw std::logic_error("pending property could not bind its copied event holder");
            commit_ordinary_property_publication(std::move(publication));
            static_assert(std::is_nothrow_swappable_v<LayerInteraction>);
            if (current_interaction) {
                if (fields.opacity) current_interaction->fade_alpha=state.fade_alpha;
                if (threshold) current_interaction->threshold=state.threshold;
            }
            std::swap(pending,state);
            forked_layer_states.merge(added);
            if (anchored_tree) layers.swap(*anchored_tree);
            else layers.advance_portable_revision();
            layer_publication_pending=true;
            if (scene_transition) scene_transition->next_properties_changed=true;
        });
    }
    bool append_ordinary_next(const ScriptTag& tag, PreparedLyc& prepared, LayerTree& tree) {
        const auto& source = pending_layer_scene;
        auto qualification = ordinary_event_qualification;
        if (!layers.shares_snapshot(tree) || !qualification.reusable_raw_projection
            || !qualification.matches(ordinary_event_key())
            || !retained_publication_cells_match(source, qualification)) return false;

        // This placement is the single list of new IDs for names, properties,
        // Scene, interactions and events. Old holders keep their existing banks.
        auto placement = layers.prepare_replacement(tag.parameters.at("id"), prepared.anchor);
        const auto& result = placement.result();
        const auto& changed = result.changes;
        if (result.outcome == LayerTreeReplaceOutcome::blocked_parent || changed.created.empty()
            || !changed.removed_ids.empty()) return false;
        auto roster = pending_layer_events.prepare_empty_roster_change(scene_root, changed.created.size(),
            remaining_event_publication_budget(), &native_layer_events);
        if (!roster) return false;

        InteractionPlacement interactions;
        interactions.local = true;
        const bool holder_receipt = pending_layer_events.prepare_refresh_bindings(
            native_layer_events, refresh_bindings, roster->snapshot_stamp);
        for (const auto& row : tree.entries()) {
            const auto id = row.second.id;
            if (!is_unforked_layer(id)) continue;
            if (!source.matches_current_descriptor(id, layer_scene)) return false;
            if (!holder_receipt || !refresh_bindings.contains(id)) {
                const auto* current_holder = native_layer_events.holder_identity(id);
                if (!current_holder || pending_layer_events.holder_identity(id) != current_holder) return false;
            }
            const auto& current = std::as_const(layer_interactions).at(id);
            if (!same_plain_interaction(std::as_const(pending_layer_interactions).at(id), current))
                interactions.values.emplace(id, current);
        }
        tree = LayerTree(layers.limits());
        auto events = pending_layer_events.stage_publication_subset(scene_root);
        OrdinaryPropertyBindings bindings;
        auto created = prepare_layer_placements(tag, prepared, changed, events, interactions.values,
                                                &bindings, {}, true);
        auto scene = source.stage_local_structure(changed.remove_roots, created);
        std::optional<Scene> replacement;
        if (!scene) {
            replacement.emplace(layer_scene_policy);
            replacement->prepare_bank_replacement(source, [&](SceneNodeId id) {
                const auto binding = layer_property_banks.find(id);
                return binding == layer_property_banks.end() || !binding->second.actual_group();
            }, std::move(created), changed.remove_roots);
            project_ordinary_property_cells(*replacement, layer_property_banks, true,
                OrdinaryPropertyProjection::publication_cells, &qualification);
        }

        const bool direct_events = pending_layer_events.fill_empty_roster_append(*roster, events)
            && pending_layer_events.can_commit_empty_roster_edit(*roster);
        std::optional<LayerEventRegistry> full_current, full_next;
        if (!direct_events) {
            full_current.emplace(native_layer_events);
            full_next.emplace(pending_layer_events);
            for (const auto& entry : changed.created)
                if (!full_next->bind(entry.id, events.holder(entry.id)))
                    throw std::length_error("actual property event binding was refused");
        }
        interactions.prepare(pending_layer_interactions, changed.removed_ids);
        auto properties = prepare_ordinary_property_publication({});
        auto publication = direct_events ? prepare_event_publication({&events}, true)
                                         : prepare_event_publication({&*full_current, &*full_next}, true);
        precheck_ordinary_property_publication(properties);
        layers.prepare_placement_commit(placement);
        if (scene && !source.can_commit_edit(*scene))
            throw std::logic_error("local layer placement became stale");
        if (direct_events && !pending_layer_events.can_commit_empty_roster_edit(*roster))
            throw std::logic_error("local layer event placement became stale");

        commit_ordinary_property_publication(std::move(properties));
        commit_event_publication(std::move(publication));
        if (scene) {
            if (!pending_layer_scene.commit_edit(std::move(*scene))) std::terminate();
        } else pending_layer_scene.swap(*replacement);
        interactions.commit(pending_layer_interactions, changed.removed_ids);
        if (direct_events) pending_layer_events.commit_empty_roster_edit(*roster);
        else {
            native_layer_events.swap(*full_current);
            pending_layer_events.swap(*full_next);
        }
        if (!layers.commit_placement(std::move(placement))) std::terminate();
        layer_property_banks.merge(bindings);
        if (!bindings.empty()) std::terminate();
        for (auto it = forked_layer_states.begin(); it != forked_layer_states.end();)
            if (!pending_layer_scene.contains(*it)) it = erase_ordinary_fork(it); else ++it;
        ordinary_event_qualification.clear();
        reuse_ordinary_event_projection(std::move(qualification));
        layer_publication_pending = true;
        collect_message_roots();
        return true;
    }
    void edit_ordinary_layer(const ScriptTag& request, BowsTextEnvelopes* bows_text = nullptr) {
        const bool native_child_lookup = native_command_returns()
            && (request.name == "lyprop" || request.name == "lyevent");
        std::optional<ScriptTag> defaulted;
        if (native_child_lookup && !request.parameters.count("id")) {
            // Native attribute lookup supplies the empty child key. It can exist.
            defaulted = request;
            defaulted->parameters.emplace("id", "");
        }
        const auto& tag = defaulted ? *defaulted : request;
        if (editing_layer_state) throw std::logic_error("recursive layer preparation is unsupported");
        struct EditGuard {
            bool& active;
            explicit EditGuard(bool& value) : active(value) { active = true; }
            ~EditGuard() { active = false; }
        };
        std::optional<PreparedLyc> prepared;
        if (native_command_returns() && tag.name == "lyc") {
            const auto id = tag.parameters.find("id");
            if (id != tag.parameters.end() && layers.lookup(id->second)) {
                // Rev3294 prepares the image and optional mask before deleting
                // the existing NEXT path. A resource failure preserves it.
                {
                    EditGuard preparation(editing_layer_state);
                    prepared.emplace(prepare_layer_creation(tag, layers));
                }
                ScriptTag remove{"lydel", {{"id", id->second}}, {}, -1};
                edit_ordinary_layer(remove);
            }
        }
        EditGuard guard(editing_layer_state);
        const auto named = tag.parameters.find("id");
        const auto message_target = named == tag.parameters.end() ? std::nullopt : layers.lookup(named->second);
        if (!message_target && buffered_layers() && native_command_returns() && active_glyph.empty()
            && !homing_glyph && builtin_command_route(tag.name) == "lydel") {
            // An absent NEXT path has no descendants to retire. Validate the
            // command envelope without staging the Scene or its event bank.
            (void)layer_delete_name(tag);
            return;
        }
        const bool fresh_next = buffered_layers() && tag.name == "lyc" && !message_target;
        const bool message = message_target && message_roots.count(message_target->id);
        const bool next_property = buffered_layers() && tag.name == "lyprop" && message_target
            && pending_layer_scene.contains(message_target->id) && !message;
        if (tag.name != "lyevent" && !fresh_next && !next_property)
            ordinary_event_qualification.clear();
        auto& property_scene = buffered_layers() ? pending_layer_scene : layer_scene;
        if (native_child_lookup && (!message_target || !property_scene.contains(message_target->id))) {
            if (tag.name == "lyevent") return;
            const auto reason = defaulted ? "target id is absent" : "layer '" + named->second + "' was not found";
            observe_runtime_diagnostic("layer_target_missing", tag.source, "lyprop: " + reason, request);
            return;
        }
        if (tag.name == "lyprop" && (!message_target || !property_scene.contains(message_target->id))) {
            // The ordinary miss contract validates the envelope/id but leaves
            // property fields opaque. Return before Scene copying/publication,
            // shader/resource preparation, animation and interaction parsing.
            LayerCommands properties(property_scene, {}, {}, true);
            (void)properties.prepare_if_present(tag);
            write_host_log(1, "lyprop: layer '" + named->second + "' was not found");
            return;
        }
        if (message) {
            if (tag.name == "lyevent") throw std::logic_error("message root pointer/link events are unsupported");
            if (tag.name == "lyprop") {
                if (scene_transition)
                    throw std::logic_error("message root properties during a Scene transition are unsupported");
                edit_message_properties(tag, *message_target, bows_text);
                return;
            }
        }
        if (tag.name=="lyevent" && edit_ordinary_event_cells(tag)) return;
        if (!buffered_layers()) {
            Scene current(layer_scene_policy); current.copy_from(layer_scene,SceneRenderStateCopy::isolated_targets);
            auto tree=layers; auto events=native_layer_events; auto states=layer_interactions;
            auto bindings=layer_property_banks;
            std::vector<SceneNodeId> removed;
            if (tag.name == "lyc") {
                if (!create_layer(tag,current,events,tree,states,&bindings,&removed,false,
                        false,nullptr,nullptr,std::move(prepared))) return;
            } else if (builtin_command_route(tag.name) == "lydel") delete_layer(tag,current,events,tree,states,&removed,false);
            else if (tag.name == "lyprop")
                configure_layer_candidate_properties(tag,current,events,tree,states,nullptr,false,bows_text);
            else configure_layer_event(tag,current,events,tree,states);
            project_ordinary_property_cells(current,bindings,false);
            std::vector<LayerPropertyWrite> writes;
            if (tag.name == "lyprop" && message_target && current.contains(message_target->id))
                append_ordinary_property_write(writes,bindings.at(message_target->id).current(),
                    current.node(message_target->id),states.at(message_target->id),events,message_target->id);
            std::vector<LayerPropertyView> retired;
            prune_ordinary_property_bindings(bindings,current,pending_layer_scene,retired);
            check_homing_scene_budget(current,homing_glyph.get());
            auto domain=(tag.name!="lyc" && builtin_command_route(tag.name)!="lydel" && retired.empty()
                && actual_groups_match_live(current,pending_layer_scene,events,pending_layer_events))
                ? std::unique_ptr<ActualDomainEdit>{}
                : prepare_actual_domain(bindings,current,pending_layer_scene,events,pending_layer_events);
            auto properties=prepare_ordinary_property_publication(std::move(writes),std::move(retired),std::move(domain));
            auto publication=prepare_event_publication({&events});
            precheck_ordinary_property_publication(properties);
            commit_ordinary_property_publication(std::move(properties));
            commit_event_publication(std::move(publication));
            layer_scene.swap(current); layers.swap(tree); native_layer_events.swap(events);
            layer_interactions.swap(states); publish_ordinary_bindings(bindings);
            layer_input.erase_nodes(removed);
            collect_message_roots();
            return;
        }
        // Live selector flip happens before Scene/resource/callback preparation.
        // No rollback-to-current or lazy reconstruction follows copy failure.
        if (tag.name == "lyprop" && message_target) {
            auto previous = projection_before_local_property(message_target->id);
            const auto owner = writable_ordinary_next(message_target->id);
            if (edit_ordinary_visual_property(tag, *message_target, owner)) {
                if (previous) reuse_ordinary_event_projection(std::move(*previous));
                return;
            }
        }
        Scene next(layer_scene_policy);
        auto tree = layers;
        // Creation/deletion edit the binding roster. Other ordinary commands
        // only read it unless final qualification finds retirement or an actual
        // Group domain edit. No borrowed entry survives IO or a callback.
        std::optional<OrdinaryPropertyBindings> changed_bindings;
        bool additions_only = fresh_next;
        std::optional<LayerTree::PlacementEdit> placement;
        std::optional<OrdinaryEventQualification> previous_projection;
        const OrdinaryEventQualification* qualified_raw=nullptr;
        const auto copy_basis=additions_only && !homing_glyph && ordinary_event_qualification.reusable_raw_projection
            ? ordinary_event_key() : OrdinaryEventQualificationKey{};
        if (additions_only) changed_bindings.emplace();
        else if (tag.name=="lyc" || builtin_command_route(tag.name)=="lydel") changed_bindings.emplace(layer_property_banks);
        const auto selected_bindings=[&]()->const OrdinaryPropertyBindings& {
            return changed_bindings?*changed_bindings:layer_property_banks;
        };
        // The ordinary creation path prepares the new Surface before its
        // final topology. A later refresh may still require a projected bank.
        if (!prepared && fresh_next && native_command_returns() && !scene_transition && !homing_glyph
            && sliders.empty() && backlog_roots.empty() && video_layers.empty() && anime_images.empty()
            && std::all_of(tag.parameters.begin(),tag.parameters.end(),[](const auto& field) {
                return field.first=="id" || field.first=="file" || field.first=="width"
                    || field.first=="height" || field.first=="color" || passive_creation_field(field.first);
            })) prepared.emplace(prepare_layer_creation(tag,tree));
        if (prepared && fresh_next && !homing_glyph && append_ordinary_next(tag, *prepared, tree)) return;
        const auto event_stamp=LayerEventRegistry::capture_refresh_stamp(pending_layer_events);
        auto next_events = pending_layer_events;
        InteractionPlacement interactions;
        auto& next_states = interactions.values;
        const Scene* creation_source = nullptr;
        if (prepared && fresh_next) {
            if (stage_unforked_layer_values(pending_layer_scene, next_events, pending_layer_interactions, tree,
                    UnforkedSceneAdmission::validated_copy, event_stamp, &next_states).empty()) {
                creation_source = &pending_layer_scene;
                interactions.local = true;
            } else next_events = pending_layer_events;
        }
        if (!creation_source) {
            next_states = pending_layer_interactions;
            copy_and_refresh_unforked_layers(next,pending_layer_scene,next_events,next_states,tree,&tag,
                message_target?message_target->id:scene_root,event_stamp);
        }
        std::set<SceneNodeId> added_forks;
        std::vector<SceneNodeId> removed_forks;
        auto current_events = native_layer_events;
        // Scene/input preparation leaves the candidate's name tree unchanged.
        const auto& target = message_target;
        const bool updates_current_layer = tag.name == "lyprop" && target && layer_scene.contains(target->id);
        std::optional<LayerInteractionStates> current_states;
        const bool writes_current_interaction = updates_current_layer &&
            (tag.parameters.count("alpha") || tag.parameters.count("clickablethreshold")
                || tag.parameters.count("dragarea") || tag.parameters.count("shadertexture"));
        if (writes_current_interaction || tag.name == "lyevent")
            current_states.emplace(layer_interactions);
        std::optional<OrdinaryMaskLoadResult> mask_update;
        const auto mask_name = tag.parameters.find("intermediate_render_mask");
        if (tag.name == "lyprop" && target && mask_name != tag.parameters.end())
            mask_update.emplace(layer_mask(mask_name->second,tag.string_charset));
        std::unique_ptr<Scene> current_mode_scene;
        std::optional<SceneEdit> local_scene;
        if (tag.name == "lyc") {
            const bool may_place_locally = creation_source && ordinary_event_qualification.reusable_raw_projection
                && ordinary_event_qualification.matches(copy_basis)
                && ordinary_event_qualification.matches(ordinary_event_key())
                && retained_publication_cells_match(*creation_source, ordinary_event_qualification);
            if (!create_layer(tag, next, next_events, tree, next_states, &*changed_bindings, nullptr, true,
                    additions_only, additions_only ? &previous_projection : nullptr,
                    additions_only ? &placement : nullptr,std::move(prepared),creation_source,
                    may_place_locally ? &local_scene : nullptr)) return;
            if (additions_only) {
                // The fresh installation already projects each new property's
                // own cache and matrix. If any existing owner needs retirement
                // or an actual Group domain, prepare the complete catalogue.
                const auto needs_domain=[&](const auto& row) {
                    return row.second.actual_group() || (!layer_scene.contains(row.first) && !next.contains(row.first)
                        && (!homing_glyph || !homing_glyph->scene.contains(row.first)));
                };
                const auto installed=[&](const auto& row) {
                    if (row.second.actual_group() || !next.contains(row.first)) return false;
                    if (row.second.producer()==OrdinaryLayerProducer::coordinator) return true;
                    const auto view=row.second.next_readonly();const auto* v=view.value_readonly();
                    const auto& node=next.node_readonly(row.first);
                    return v && layer_property_owners->owns(view) && !v->emote_surface
                        && node.matrix_cache==v->node.matrix_cache && node.ordinary_cache==v->node.ordinary_cache
                        && node.ordinary_mask_transition==v->node.ordinary_mask_transition;
                };
                // The proof must describe the same descriptors before bank
                // preparation and after resource providers have returned.
                const bool known=previous_projection && previous_projection->reusable_raw_projection
                    && !homing_glyph && previous_projection->key.same_as(copy_basis);
                if (local_scene && !known)
                    throw std::logic_error("local layer placement lost its retained property qualification");
                additions_only=local_scene || ((known || std::none_of(layer_property_banks.begin(),layer_property_banks.end(),needs_domain))
                    && std::all_of(changed_bindings->begin(),changed_bindings->end(),installed));
                if (additions_only && known) qualified_raw=&*previous_projection;
                if (!additions_only) {
                    auto complete=layer_property_banks;
                    complete.merge(*changed_bindings);
                    if (!changed_bindings->empty()) throw std::logic_error("duplicate property identity binding");
                    changed_bindings->swap(complete);
                }
            }
        }
        else if (builtin_command_route(tag.name) == "lydel") delete_layer(tag, next, next_events, tree, next_states);
        else if (tag.name == "lyprop") {
            if (target) {
                const auto owner=selected_bindings().at(target->id).next_readonly();
                if (next_events.holder(target->id)!=owner.event_state()) {
                    // First successful fork (including a later retry after
                    // command preparation failed) projects its actual copied
                    // scalar value before binding. No second target clone.
                    const auto value=owner.snapshot();
                    update_bank_node(next,target->id,value.node);
                    if (layer_scene.contains(target->id))
                        next_states.at(target->id)=layer_interactions.at(target->id);
                    auto& state=next_states.at(target->id);
                    state.transform=value.transform; state.shader=value.shader;
                    state.color_multiply=static_cast<std::int32_t>(value.color_multiply);
                    tree.set_anchor(target->id,state.transform.anchor);
                }
                if (!next_events.bind(target->id,owner.event_state()))
                    throw std::logic_error("next Scene candidate could not bind its copied property holder");
            }
            configure_layer_candidate_properties(tag, next, next_events, tree, next_states,
                                       mask_update ? &*mask_update : nullptr, false, bows_text);
            if (target) {
                if (selected_bindings().at(target->id).distinct() && !forked_layer_states.count(target->id)) added_forks.insert(target->id); // Includes id-only/ignored fields.
                if (updates_current_layer) {
                    if (tag.parameters.count("intermediate_render")) {
                        auto shared = layer_scene.node(target->id).intermediate;
                        const auto pending_mode = next.node(target->id).intermediate;
                        if (shared.enabled != pending_mode.enabled || shared.raw_format != pending_mode.raw_format) {
                            // Wrapper mode is shared; geometry remains owned by each property version.
                            shared.enabled = pending_mode.enabled;
                            shared.raw_format = pending_mode.raw_format;
                            current_mode_scene = std::make_unique<Scene>(layer_scene_policy);
                            current_mode_scene->copy_from(layer_scene);
                            populate_scene_envelopes(*current_mode_scene, layer_interactions, anime, anime_images, false, bows_text);
                            current_mode_scene->set_intermediate_render(target->id, std::move(shared));
                        }
                    }
                    if (mask_update) {
                        if (!current_mode_scene) {
                            current_mode_scene = std::make_unique<Scene>(layer_scene_policy);
                            current_mode_scene->copy_from(layer_scene);
                            populate_scene_envelopes(*current_mode_scene, layer_interactions, anime, anime_images, false, bows_text);
                        }
                        apply_layer_mask(*current_mode_scene, *target, *mask_update);
                    }
                    const auto& pending = next_states.at(target->id);
                    if (tag.parameters.count("shadertexture")) {
                        auto& current = current_states->at(target->id);
                        auto joined=current.shader.read();
                        joined.textures=pending.shader.read().textures;
                        current.shader=std::move(joined);
                        if (!current_mode_scene) {
                            current_mode_scene=std::make_unique<Scene>(layer_scene_policy);
                            current_mode_scene->copy_from(layer_scene);
                            populate_scene_envelopes(*current_mode_scene,*current_states,anime,anime_images,false,bows_text);
                        }
                        auto visible=current_mode_scene->node(target->id);
                        visible.shader=!current.shader.read().shader.empty() && layer_shaders.find(current.shader.read().shader)
                            ? layer_shaders.prepare_retained_draw(current.shader.read()) : nullptr;
                        current_mode_scene->update(target->id,std::move(visible));
                    }
                    if (writes_current_interaction) {
                        auto& current = current_states->at(target->id);
                        if (tag.parameters.count("alpha")) current.fade_alpha = pending.fade_alpha;
                        if (tag.parameters.count("clickablethreshold")) current.threshold = pending.threshold;
                        if (tag.parameters.count("dragarea")) current.drag_area = pending.drag_area;
                    }
                    if (tag.parameters.count("draggable"))
                        current_events.set_draggable(target->id, next_events.state(target->id)->draggable);
                }
            }
        } else {
            configure_layer_event(tag, next, next_events, tree, next_states);
            if (target && layer_scene.contains(target->id))
                configure_layer_event(tag, layer_scene, current_events, current_layers, *current_states, target);
        }
        const auto& retained_scene = local_scene ? pending_layer_scene : next;
        for (auto id:forked_layer_states) if (!retained_scene.contains(id)) removed_forks.push_back(id);
        if (!local_scene)
            project_ordinary_property_cells(next,additions_only?layer_property_banks:selected_bindings(),true,
                OrdinaryPropertyProjection::publication_cells,qualified_raw);
        if (current_mode_scene) project_ordinary_property_cells(*current_mode_scene,selected_bindings(),false);
        check_homing_scene_budget(current_mode_scene ? *current_mode_scene : layer_scene, homing_glyph.get());
        if (!local_scene) check_homing_scene_budget(next, homing_glyph.get());
        std::vector<LayerPropertyWrite> writes;
        if (tag.name == "lyprop" && target) {
            if (current_mode_scene) {
                const auto& interactions = current_states ? *current_states : layer_interactions;
                append_ordinary_property_write(writes,selected_bindings().at(target->id).current(),
                    current_mode_scene->node(target->id),interactions.at(target->id),current_events,target->id);
            }
            append_ordinary_property_write(writes,selected_bindings().at(target->id).next_readonly(),
                next.node(target->id),next_states.at(target->id),next_events,target->id);
        }
        std::vector<LayerPropertyView> retired;
        const auto& visible=current_mode_scene?*current_mode_scene:layer_scene;
        if (!changed_bindings && (!actual_groups_match_live(visible,next,current_events,next_events)
            || std::any_of(layer_property_banks.begin(),layer_property_banks.end(),
                [&](const auto& item) {
                    return !visible.contains(item.first) && !next.contains(item.first)
                        && (!homing_glyph || !homing_glyph->scene.contains(item.first));
                }))) changed_bindings.emplace(layer_property_banks);
        std::unique_ptr<ActualDomainEdit> domain;
        if (changed_bindings && !additions_only) {
            prune_ordinary_property_bindings(*changed_bindings,visible,next,retired);
            domain=prepare_actual_domain(*changed_bindings,visible,next,current_events,next_events);
        }
        auto properties=prepare_ordinary_property_publication(std::move(writes),std::move(retired),std::move(domain));
        const bool serial_rosters = additions_only || builtin_command_route(tag.name) == "lydel";
        const std::vector<SceneNodeId> no_removals;
        interactions.prepare(pending_layer_interactions, no_removals);
        auto publication=prepare_event_publication({&current_events,&next_events}, serial_rosters);
        precheck_ordinary_property_publication(properties);
        if (placement) layers.prepare_placement_commit(*placement);
        if (local_scene && !pending_layer_scene.can_commit_edit(*local_scene))
            throw std::logic_error("local layer placement became stale");
        // G commit retains old values; U commit retains old event values. With
        // no callbacks/allocation between these checks/commits neither invalidates
        // the other's observed identities. Scene and bindings swap last.
        commit_ordinary_property_publication(std::move(properties));
        commit_event_publication(std::move(publication));
        // All IO, validation and allocation precede the serial nonallocating commit.
        if (current_mode_scene) layer_scene.swap(*current_mode_scene);
        if (local_scene) {
            if (!pending_layer_scene.commit_edit(std::move(*local_scene))) std::terminate();
        } else pending_layer_scene.swap(next);
        if (placement) {
            if (!layers.commit_placement(std::move(*placement))) std::terminate();
        } else layers.swap(tree);
        pending_layer_events.swap(next_events);
        interactions.commit(pending_layer_interactions, no_removals);
        ordinary_event_qualification.clear();
        forked_layer_states.merge(added_forks);
        for (auto id:removed_forks) forked_layer_states.erase(id);
        native_layer_events.swap(current_events);
        if (current_states) layer_interactions.swap(*current_states);
        if (additions_only) {
            // A fresh raw binding installs its own event holder and projectable
            // cells. Existing NEXT rows either kept their selected property or
            // refreshed from the same (unforked) CURRENT selection.
            layer_property_banks.merge(*changed_bindings);
            if (!changed_bindings->empty()) std::terminate();
            if (previous_projection) reuse_ordinary_event_projection(std::move(*previous_projection));
        } else if (changed_bindings) publish_ordinary_bindings(*changed_bindings);
        if (tag.name != "lyevent") layer_publication_pending = true;
        if (scene_transition && tag.name == "lyprop") scene_transition->next_properties_changed = true;
        collect_message_roots();
    }
    void rename_ordinary_layer(const ScriptTag& tag) {
        if (editing_layer_state || loading_asb_program || reading_script_resource)
            throw std::logic_error("lyrename during layer preparation/loading is unsupported");
        const auto field = [&](const char* key) -> std::string {
            const auto found = tag.parameters.find(key);
            return found == tag.parameters.end() ? std::string{} : found->second;
        };
        const auto id = field("id"), to = field("to");
        const auto source = layers.lookup(id);
        if (!source) {
            const std::string message = "指定されたレイヤーが見つかりません。";
            observe_runtime_diagnostic("layer_target_missing", tag.source, message, tag);
            return;
        }
        if (to.empty()) throw std::invalid_argument("lyrename destination must not be empty");
        struct EditGuard {
            bool& active;
            explicit EditGuard(bool& value) : active(value) { active = true; }
            ~EditGuard() { active = false; }
        } guard(editing_layer_state);
        auto tree = layers;
        auto changes = tree.stage_rename(id, to);
        if (changes.moved.remove_roots.empty()) return;
        std::vector<SceneNodeId> affected = changes.moved.removed_ids;
        affected.insert(affected.end(), changes.replaced.removed_ids.begin(), changes.replaced.removed_ids.end());
        const auto contains = [&](SceneNodeId node) {
            return std::find(affected.begin(), affected.end(), node) != affected.end();
        };
        std::set<const void*> actual_group_members;
        for (const auto& item : layer_property_banks) if (const auto group = item.second.actual_group()) {
            actual_group_members.insert(group->identity());
            for (const auto pending : {false,true})
                for (const auto& member : group->named_children(pending))
                    actual_group_members.insert(member.second->identity());
        }
        for (const auto node : affected) {
            if (message_roots.count(node) || backlog_roots.count(node))
                throw std::logic_error("lyrename of message layers is unsupported");
            const auto own = layer_property_banks.find(node);
            if (own != layer_property_banks.end() && own->second.actual_identity()
                && actual_group_members.count(own->second.actual_identity()))
                throw std::logic_error("lyrename of actual Group members is unsupported");
            for (const auto* bank : std::array<const LayerTree*,2>{&visible_layer_tree(), &layers}) {
                auto current = node;
                while (current != scene_root) {
                    const auto binding = layer_property_banks.find(current);
                    if (binding != layer_property_banks.end() && binding->second.actual_group())
                        throw std::logic_error("lyrename of actual Group members is unsupported");
                    const auto entry = std::find_if(bank->entries().begin(), bank->entries().end(),
                        [&](const auto& item) { return item.second.id == current; });
                    if (entry == bank->entries().end()) break;
                    current = entry->second.parent;
                }
            }
        }
        for (auto parent = changes.rebound.front().parent; parent != scene_root;) {
            const auto binding = layer_property_banks.find(parent);
            if (binding != layer_property_banks.end() && binding->second.actual_group())
                throw std::logic_error("lyrename of actual Group members is unsupported");
            const auto entry = std::find_if(tree.entries().begin(), tree.entries().end(),
                [&](const auto& item) { return item.second.id == parent; });
            if (entry == tree.entries().end()) break;
            parent = entry->second.parent;
        }
        const auto named_affected = [&](std::string_view name) {
            if (name.empty()) return false;
            try {
                const auto target = layers.lookup(name);
                return target && contains(target->id);
            } catch (const std::invalid_argument&) { return false; }
              catch (const std::length_error&) { return false; }
        };
        if (named_affected(active_glyph) || named_affected(backlog_message_layer)
            || named_affected(backlog_layer_name)
            || (script.video_wait() && named_affected(script.video_wait()->name)))
            throw std::logic_error("lyrename of referenced layer state is unsupported");
        for (const auto& item : glyph_configurations)
            if (named_affected(item.first) || (item.second.enabled && named_affected(item.second.layer))
                || (item.second.rp_enabled && named_affected(item.second.rp_layer)))
                throw std::logic_error("lyrename of referenced layer state is unsupported");
        for (const auto& item : pending_history)
            if (named_affected(item.first))
                throw std::logic_error("lyrename of referenced layer state is unsupported");
        for (const auto& item : backlog_icons)
            if (item.second.enabled && named_affected(item.second.layer))
                throw std::logic_error("lyrename of referenced layer state is unsupported");
        for (const auto& name : backlog_hide_layers)
            if (named_affected(name))
                throw std::logic_error("lyrename of referenced layer state is unsupported");
        if (deferred_layer_events.replaying())
            throw std::logic_error("lyrename during deferred layer replay is unsupported");
        const auto deferred = deferred_layer_events.capture_state();
        for (const auto* blocks : {&deferred.pending, &deferred.suspended})
            for (const auto& block : *blocks)
                for (const auto& param : block.parameters)
                    if ((param.first == "id" || param.first == "layer" || param.first == "to")
                        && named_affected(param.second))
                        throw std::logic_error("lyrename of referenced deferred layer event is unsupported");

        auto stage = bows_stage_layers;
        for (const auto& old : changes.moved.removed_names) {
            const auto found = stage.find(old);
            if (found == stage.end()) continue;
            auto blocks = std::move(found->second);
            stage.erase(found);
            const auto next = to + old.substr(id.size());
            for (auto& block : blocks) block.parameters["id"] = next;
            std::size_t pos = 0;
            while ((pos = next.find('.', pos)) != std::string::npos) {
                stage.try_emplace(next.substr(0, pos));
                ++pos;
            }
            stage.insert_or_assign(next, std::move(blocks));
        }

        Scene scene(layer_scene_policy);
        auto events = buffered_layers() ? pending_layer_events : native_layer_events;
        auto states = buffered_layers() ? pending_layer_interactions : layer_interactions;
        auto bindings = layer_property_banks;
        if (buffered_layers()) copy_and_refresh_unforked_layers(scene,pending_layer_scene,events,states,layers);
        else scene.copy_from(layer_scene,SceneRenderStateCopy::isolated_targets);
        const auto root = changes.moved.remove_roots.front();
        scene.reparent(root, scene_root);
        remove_layer_changes(changes.replaced, scene, events, states, false);
        std::vector<SceneNewNode> parents;
        parents.reserve(changes.created_parents.size());
        for (const auto& entry : changes.created_parents) {
            SceneNode node;
            node.properties.z = entry.sibling;
            node.properties.sibling_name = entry.sibling_name;
            node.properties.sibling_kind = entry.sibling_kind;
            LayerInteraction interaction;
            states.emplace(entry.id, interaction);
            const auto property = create_ordinary_property(bindings,entry.id,node,interaction,events,
                OrdinaryLayerProducer::plain_group,
                entry.name.substr(entry.name.rfind('.') == std::string::npos ? 0 : entry.name.rfind('.') + 1));
            const auto& value = *property.value_readonly();
            node.matrix_cache = value.node.matrix_cache;
            node.ordinary_cache = value.node.ordinary_cache;
            node.ordinary_mask_transition = value.node.ordinary_mask_transition;
            parents.push_back({entry.id,std::move(node),entry.parent});
        }
        if (!parents.empty()) {
            auto edit = scene.stage_edit({},std::move(parents));
            if (!scene.commit_edit(std::move(edit)))
                throw std::logic_error("layer graph changed during rename preparation");
        }
        const auto& rebound = changes.rebound.front();
        auto root_node = scene.node(root);
        root_node.properties.z = rebound.sibling;
        root_node.properties.sibling_name = rebound.sibling_name;
        root_node.properties.sibling_kind = rebound.sibling_kind;
        scene.update(root,std::move(root_node));
        scene.reparent(root,rebound.parent);
        const auto root_binding = bindings.find(root);
        if (root_binding != bindings.end())
            root_binding->second.set_producer(root_binding->second.producer(),
                rebound.name.substr(rebound.name.rfind('.') == std::string::npos ? 0 : rebound.name.rfind('.') + 1));
        project_ordinary_property_cells(scene,bindings,buffered_layers());
        check_homing_scene_budget(scene,homing_glyph.get());
        std::vector<LayerPropertyView> retired;
        prune_ordinary_property_bindings(bindings,buffered_layers() ? layer_scene : scene,scene,retired);
        auto current_events = native_layer_events;
        auto domain = prepare_actual_domain(bindings,buffered_layers() ? layer_scene : scene,scene,
                                            buffered_layers() ? current_events : events,events);
        auto properties = prepare_ordinary_property_publication({},std::move(retired),std::move(domain));
        auto publication = prepare_event_publication({buffered_layers() ? &current_events : nullptr,&events});
        precheck_ordinary_property_publication(properties);
        commit_ordinary_property_publication(std::move(properties));
        commit_event_publication(std::move(publication));
        if (buffered_layers()) {
            pending_layer_scene.swap(scene);
            pending_layer_events.swap(events);
            pending_layer_interactions.swap(states);
            native_layer_events.swap(current_events);
            for (auto it = forked_layer_states.begin(); it != forked_layer_states.end();)
                if (!pending_layer_scene.contains(*it)) it = forked_layer_states.erase(it); else ++it;
            layer_publication_pending = true;
        } else {
            layer_scene.swap(scene);
            native_layer_events.swap(events);
            layer_interactions.swap(states);
            layer_input.erase_nodes(changes.replaced.removed_ids);
        }
        layers.swap(tree);
        bows_stage_layers.swap(stage);
        publish_ordinary_bindings(bindings);
        ordinary_event_qualification.clear();
        collect_message_roots();
    }
    void set_layer_direct_properties(std::string_view name,const LayerDirectPropertyUpdate& update) {
        if (editing_layer_state || reading_script_resource)
            throw std::logic_error("direct layer mutation during layer/resource preparation is unsupported");
        const auto target=layers.lookup(name);
        if (!target) throw std::invalid_argument("direct layer properties require an existing owner");
        if (message_roots.count(target->id) || sliders.count(target->id) || backlog_roots.count(target->id)
            || has_bound_animation(target->id) || video_layers.count(target->id))
            throw std::logic_error("direct properties require an ordinary image/solid/group owner");
        struct Guard { bool& flag; explicit Guard(bool& value):flag(value){flag=true;} ~Guard(){flag=false;} } guard(editing_layer_state);
        Scene current(layer_scene_policy),next(layer_scene_policy);
        current.copy_from(layer_scene); next.copy_from(pending_layer_scene);
        auto current_states=layer_interactions,next_states=pending_layer_interactions;
        auto current_events=native_layer_events,next_events=pending_layer_events;
        auto current_tree=current_layers,next_tree=layers;
        if (buffered_layers()) refresh_unforked_layers(next,next_events,next_states,next_tree);
        project_ordinary_property_cells(current,layer_property_banks,false);
        if (buffered_layers()) project_ordinary_property_cells(next,layer_property_banks,true);
        const auto apply=[&](Scene& view,auto& states,auto& events,auto& tree) {
            if (!view.contains(target->id)) return;
            auto& state=states.at(target->id);
            auto candidate=prepare_layer_direct_properties(view.node(target->id),state.transform,state.shader.read(),update,layer_shaders);
            require_runtime_effect_source(candidate.node);
            const auto prior=view.node(target->id).properties.visible;
            if (events.needs_visibility_seed(target->id,prior,candidate.node.properties.visible))
                events.visibility_changed(target->id,prior,candidate.node.properties.visible,
                    native_layer_hit(target->id,&candidate.node,&state,&view,&states));
            view.update(target->id,std::move(candidate.node));
            state.transform=std::move(candidate.transform); state.shader=std::move(candidate.shader);
            if (update.color_multiply)
                state.color_multiply=static_cast<std::int32_t>(*update.color_multiply);
            tree.set_anchor(target->id,state.transform.anchor);
        };
        // Current and next keep unrelated properties/resources from their own banks.
        apply(current,current_states,current_events,buffered_layers() ? current_tree : next_tree);
        if (buffered_layers()) {
            const auto& binding=layer_property_banks.at(target->id);
            if (binding.current().same_owner(binding.next_readonly())) {
                if (next.contains(target->id) && current.contains(target->id)) {
                    update_bank_node(next,target->id,current.node(target->id));
                    next_states.at(target->id)=current_states.at(target->id);
                    if (!next_events.share_node_from(target->id,current_events))
                        throw std::logic_error("direct dual-bank property could not retain its shared event cell");
                    next_tree.set_anchor(target->id,next_states.at(target->id).transform.anchor);
                } else if (next.contains(target->id))
                    apply(next,next_states,next_events,next_tree); // pending-only creation
            } else apply(next,next_states,next_events,next_tree);
        }
        check_homing_scene_budget(current,homing_glyph.get());
        if (buffered_layers()) check_homing_scene_budget(next,homing_glyph.get());
        const auto& binding=layer_property_banks.at(target->id);
        std::vector<LayerPropertyWrite> writes;
        if (current.contains(target->id))
            append_ordinary_property_write(writes,binding.current(),current.node(target->id),
                current_states.at(target->id),current_events,target->id);
        if (buffered_layers() && next.contains(target->id)
            && (!current.contains(target->id) || !binding.current().same_owner(binding.next_readonly())))
            append_ordinary_property_write(writes,binding.next_readonly(),next.node(target->id),
                next_states.at(target->id),next_events,target->id);
        auto properties=prepare_ordinary_property_publication(std::move(writes));
        auto publication=prepare_event_publication({&current_events,buffered_layers() ? &next_events : nullptr});
        precheck_ordinary_property_publication(properties);
        commit_ordinary_property_publication(std::move(properties));
        commit_event_publication(std::move(publication));
        layer_scene.swap(current); layer_interactions.swap(current_states); native_layer_events.swap(current_events);
        layers.swap(next_tree);
        if (buffered_layers()) {
            current_layers.swap(current_tree); pending_layer_scene.swap(next);
            pending_layer_interactions.swap(next_states); pending_layer_events.swap(next_events);
        }
    }
    void collect_message_roots() noexcept {
        collect_slider_owners();
        collect_backlog_roots();
        collect_anime();
        collect_video();
        std::array<TextOwnerId, LayerTree::maximum_nodes * 2> retained{};
        std::size_t count = 0;
        for (auto it = message_roots.begin(); it != message_roots.end();) {
            if (!layer_scene.contains(it->first) && (!buffered_layers() || !pending_layer_scene.contains(it->first))
                && (!homing_glyph || !homing_glyph->scene.contains(it->first)))
                it = message_roots.erase(it);
            else {
                if (count == retained.size()) std::terminate();
                retained[count++] = it->second;
                ++it;
            }
        }
        auto& text = text_layers.actual_timeline();
        text_layers.collect_retired(retained.data(), count);
        for (auto it = message_presentations.begin(); it != message_presentations.end();) {
            if (!text.contains_owner(it->first)) it = message_presentations.erase(it);
            else ++it;
        }
    }
    struct FrameSceneContent {
        SceneContent quads;
        SceneAttachments attachments;
    };
    struct TextDrawPreparation {
        TextLayers& text;
        std::optional<TextLayersRollback> undo;
        explicit TextDrawPreparation(TextLayers& owner, bool retained) : text(owner) {
            if (retained) undo.emplace(text.stage_rollback());
        }
        ~TextDrawPreparation() {
            if (undo && !text.rollback(std::move(*undo))) std::terminate();
        }
        DrawList publish(DrawList result) { undo.reset(); return result; }
    };
    SceneAttachment wait_icon_attachment(TextOwnerId owner, const TextWaitIconDraw& icon,
                                         unsigned width, unsigned height, bool render_authority = true,
                                         const AnimationPhaseBatch* animation_phase = nullptr) const {
        if (!homing_glyph || icon.holder.get() != &homing_glyph->identity
            || owner != homing_glyph->destination)
            throw std::logic_error("wait icon draw has no matching actual holder");
        auto snapshot = std::make_shared<Scene>(layer_scene_policy);
        const auto resolved = resolved_layer_shaders(homing_glyph->scene, &homing_glyph->states);
        snapshot->copy_from(resolved ? *resolved : homing_glyph->scene,
            render_authority ? SceneRenderStateCopy::shared : SceneRenderStateCopy::independent);
        auto content = message_content(*snapshot, width, height, render_authority, false, animation_phase);
        if (!content.attachments.empty())
            throw std::logic_error("nested wait icon attachments would create a draw cycle");
        SceneAttachment attachment;
        attachment.command_index = icon.command_index;
        attachment.scene = std::move(snapshot);
        attachment.subtree_root = icon.holder->root;
        attachment.content = std::make_shared<const SceneContent>(std::move(content.quads));
        attachment.transform = icon.transform;
        attachment.tint.a *= std::clamp(icon.opacity, 0.0, 1.0);
        attachment.clip = icon.clip;
        return attachment;
    }
    FrameSceneContent message_content(const Scene& scene, unsigned width, unsigned height,
                                      bool render_authority = true, bool pending = false,
                                      const AnimationPhaseBatch* animation_phase = nullptr) const {
        FrameSceneContent content;
        append_animation_attachments(content.attachments,scene,pending,animation_phase);
        for (const auto& slider : sliders) if (scene.contains(slider.first))
            content.quads.emplace(slider.first, slider.second->draw_quads());
        for (const auto& root : backlog_roots) if (scene.contains(root.first))
            content.quads.emplace(root.first,backlog_content(scene,root.first,*root.second));
        if (video) for (const auto& item : video_layers) {
            if (!scene.contains(item.first)) continue;
            const auto image = video->image(item.second);
            if (!image) continue;
            DrawQuad draw;
            draw.image = image;
            draw.bounds = {0, 0, static_cast<double>(image->width), static_cast<double>(image->height)};
            content.quads[item.first].push_back(std::move(draw));
        }
        const auto hidden = project_message_hidden && !hide_uses_alpha
            ? text_layers.actual_timeline().message_owner(text_layers.snapshot().text.selected) : TextOwnerId{};
        for (const auto& root : message_roots) {
            if (!scene.contains(root.first) || root.second == hidden) continue;
            auto text = text_layers.owner_draw_list(root.second, width, height);
            for (const auto& icon : text_layers.owner_wait_icon_draws(root.second)) {
                if (icon.command_index > text.commands.size())
                    throw std::logic_error("wait icon block draw position is invalid");
                content.attachments[root.first].push_back(wait_icon_attachment(root.second, icon, width, height,
                    render_authority,animation_phase));
            }
            content.quads.emplace(root.first, std::move(text.commands));
        }
        for (const auto& outgoing : backlog_outgoing_text)
            if (outgoing.root && scene.contains(*outgoing.root)) {
                auto quads = backlog_outgoing_commands(outgoing, width, height);
                auto& destination = content.quads[*outgoing.root];
                destination.insert(destination.end(), quads.begin(), quads.end());
            }
        return content;
    }
    std::unique_ptr<Scene> resolved_layer_shaders(const Scene& scene,
            const LayerInteractionStates* selected_states = nullptr) const {
        std::unique_ptr<Scene> shader_scene;
        for (const auto* states : {&layer_interactions, &pending_layer_interactions}) {
            for (const auto& state : *states) {
                if (!scene.contains(state.first) || (states==&pending_layer_interactions
                        && layer_interactions.find(state.first)!=layer_interactions.end())) continue;
                const auto& stored=scene.node_readonly(state.first).shader;
                const auto& selected=selected_states?*selected_states:layer_interactions;
                const auto owned=selected.find(state.first);
                if (!stored && (owned==selected.end() || owned->second.shader.read().shader.empty())) continue;
                const auto& key=stored?stored->program->source.id:owned->second.shader.read().shader;
                const auto current=layer_shaders.find(key);
                if (stored && current==stored->program) continue;
                if (!current && rebuild_options.use_default_for_missing_layer_shader && !stored) continue;
                LayerShaderBinding held=stored?LayerShaderBinding{key,stored->constants,stored->textures}:owned->second.shader.read();
                auto node=scene.node(state.first);
                if (!shader_scene) {
                    shader_scene = std::make_unique<Scene>(layer_scene_policy);
                    shader_scene->copy_from(scene, SceneRenderStateCopy::shared);
                }
                if (!current && rebuild_options.use_default_for_missing_layer_shader)
                    node.shader.reset();
                else node.shader = layer_shaders.prepare_retained_draw(held);
                shader_scene->update(state.first, std::move(node));
            }
        }
        if (buffered_layers()) {
            const auto& states = selected_states ? *selected_states : layer_interactions;
            const bool subtree_attachment = homing_glyph && &scene == &homing_glyph->scene;
            for (const auto& state : states) {
                if (!scene.contains(state.first)) continue;
                const bool positive_scale = state.second.transform.scale.x > 0
                    && state.second.transform.scale.y > 0;
                if (positive_scale && (!subtree_attachment || layer_call_alpha(scene, states, state.first, false)))
                    continue;
                const auto& current_scene = shader_scene ? *shader_scene : scene;
                if (!current_scene.node_readonly(state.first).properties.visible) continue;
                auto node = current_scene.node(state.first);
                if (!shader_scene) {
                    shader_scene = std::make_unique<Scene>(layer_scene_policy);
                    shader_scene->copy_from(scene, SceneRenderStateCopy::shared);
                }
                // Native positive-scale admission affects this display view,
                // while the live properties/IDs/animation clocks stay intact.
                node.properties.visible = false;
                shader_scene->update(state.first, std::move(node));
            }
        }
        bool has_logical_owner = false;
        for (const auto& item : anime_images) has_logical_owner = has_logical_owner || scene.contains(item.first);
        for (const auto& item : video_layers) has_logical_owner = has_logical_owner || scene.contains(item.first);
        for (const auto& item : message_roots) has_logical_owner = has_logical_owner || scene.contains(item.first);
        for (const auto& item : backlog_roots) has_logical_owner = has_logical_owner || scene.contains(item.first);
        if (has_logical_owner) {
            refresh_backlog_views();
            const auto& states = selected_states ? *selected_states : layer_interactions;
            const auto ensure_shader_scene = [&]() -> Scene& {
                if (!shader_scene) {
                    shader_scene = std::make_unique<Scene>(layer_scene_policy);
                    shader_scene->copy_from(scene, SceneRenderStateCopy::shared);
                }
                return *shader_scene;
            };
            for (const auto& binding : backlog_roots) {
                const auto& current = shader_scene ? *shader_scene : scene;
                if (!current.contains(binding.first)) continue;
                const auto& view = *binding.second;
                const auto& existing = current.node_readonly(binding.first);
                Affine2D next_transform = existing.properties.transform;
                if (backlog_position_in_scene(binding.first, view))
                    next_transform = view.bound_position().snapshot().node.properties.transform;
                auto next_envelope = backlog_envelope(view);
                if (same_affine(existing.properties.transform, next_transform)
                    && same_logical_envelope(existing.logical_envelope, next_envelope)) continue;
                auto& target_scene = ensure_shader_scene();
                auto node = target_scene.node(binding.first);
                node.properties.transform = next_transform;
                node.logical_envelope = std::move(next_envelope);
                target_scene.update(binding.first, std::move(node));
            }
            for (const auto& item : sliders) {
                const auto& current = shader_scene ? *shader_scene : scene;
                if (!current.contains(item.first)) continue;
                auto next_envelope = ui_content_envelope(item.second->draw_quads());
                if (same_logical_envelope(current.node_readonly(item.first).logical_envelope, next_envelope)) continue;
                auto& target_scene = ensure_shader_scene();
                auto node = target_scene.node(item.first);
                node.logical_envelope = std::move(next_envelope);
                target_scene.update(item.first, std::move(node));
            }
            for (const auto& item : anime_images) {
                const auto& current = shader_scene ? *shader_scene : scene;
                if (!current.contains(item.first)) continue;
                auto next_envelope = logical_surface_envelope(SceneLogicalEnvelopeKind::anime_key0,
                    anime_logical_dimensions(item.first, anime, anime_images));
                if (same_logical_envelope(current.node_readonly(item.first).logical_envelope, next_envelope)) continue;
                auto& target_scene = ensure_shader_scene();
                auto node = target_scene.node(item.first);
                node.logical_envelope = std::move(next_envelope);
                target_scene.update(item.first, std::move(node));
            }
            for (const auto& item : video_layers) {
                const auto& current = shader_scene ? *shader_scene : scene;
                if (!current.contains(item.first)) continue;
                const auto state = states.find(item.first);
                if (state == states.end()) throw std::logic_error("video selected geometry owner is missing");
                const auto& existing = current.node_readonly(item.first);
                auto next_envelope = logical_surface_envelope(SceneLogicalEnvelopeKind::video_selected_ilayer,
                    video_logical_dimensions(existing, state->second));
                if (same_logical_envelope(existing.logical_envelope, next_envelope)) continue;
                auto& target_scene = ensure_shader_scene();
                auto node = target_scene.node(item.first);
                node.logical_envelope = std::move(next_envelope);
                target_scene.update(item.first, std::move(node));
            }
            for (const auto& item : message_roots) {
                const auto& current = shader_scene ? *shader_scene : scene;
                if (!current.contains(item.first)) continue;
                auto next_envelope=text_layers.owner_logical_envelope(item.second,false,current.node_readonly(item.first).logical_envelope);
                if (same_logical_envelope(current.node_readonly(item.first).logical_envelope, next_envelope)) continue;
                auto& target_scene = ensure_shader_scene();
                auto node = target_scene.node(item.first);
                node.logical_envelope = std::move(next_envelope);
                target_scene.update(item.first, std::move(node));
            }
        }
        return shader_scene;
    }
    DrawList flatten_frame(const Scene& scene, unsigned width, unsigned height, Color clear,
            const SceneContent& content, const std::vector<DrawQuad>& overlay = {}, bool pending = false,
            const SceneAttachments& attachments = {}) const {
        const auto& cache = pending ? next_raster_cache : current_raster_cache;
        if(has_actual_group_domain()) return flatten_actual_frame(scene,width,height,clear,content,overlay,pending,attachments,cache.get());
        return scene.flatten_surface_outputs(width, height, clear, content, overlay,
            attachments, surface_cache(), cache.get(), nullptr,
            std::dynamic_pointer_cast<SceneIntermediateRenderer>(rebuild_options.layer_gpu_renderer));
    }
    DrawList flatten_frame(const Scene& scene, unsigned width, unsigned height, Color clear,
            const FrameSceneContent& content, const std::vector<DrawQuad>& overlay = {}, bool pending = false) const {
        return flatten_frame(scene, width, height, clear, content.quads, overlay, pending, content.attachments);
    }
    static PixelRect translated_text_clip(PixelRect clip, Affine2D transform) {
        if (!clip.width || !clip.height) return {0, 0, 0, 0};
        if (transform.a != 1 || transform.b != 0 || transform.c != 0 || transform.d != 1)
            throw std::logic_error("wait icon clip under nontranslation text presentation is unsupported");
        const auto left = std::floor(double(clip.x) + transform.tx);
        const auto top = std::floor(double(clip.y) + transform.ty);
        const auto right = std::ceil(double(clip.x) + clip.width + transform.tx);
        const auto bottom = std::ceil(double(clip.y) + clip.height + transform.ty);
        if (left < INT_MIN || top < INT_MIN || right > INT_MAX || bottom > INT_MAX
            || right - left > INT_MAX || bottom - top > INT_MAX)
            throw std::out_of_range("wait icon clip exceeds frame coordinates");
        return {int(left), int(top), int(right - left), int(bottom - top)};
    }
    DrawList ordinary_frame(const Scene& scene, unsigned width, unsigned height, Color clear,
            const std::shared_ptr<const RgbaImage>& snapshot = {}, float alpha = 0,
            std::size_t retained_snapshot_bytes = 0, bool unlayered_messages = true,
            const SurfaceCache::Image& candidate_avoid = {},
            const std::optional<RuleTransitionDraw>& rule = {}, bool pending_cache = false,
            const LayerInteractionStates* selected_states = nullptr,
            bool advance_animations = true) const {
        AnimationPhaseBatch animation_phase;
        const auto& frame_states=selected_states ? *selected_states
            : (pending_cache ? pending_layer_interactions : layer_interactions);
        if (homing_glyph) for (const auto& binding : layer_property_banks)
            if (homing_glyph->scene.contains(binding.first) && has_bound_animation(binding.first))
                throw std::logic_error("held homing Animation requires its captured actual property binding");
        std::vector<LayerPropertyView> used_animation;
        if (advance_animations) {
            // A settled cached or alpha-zero owner still has a real GetUpdate
            // deadline. Query before deciding its Display call, using the already
            // sampled common Now; this can publish dirty4 without drawing a frame.
            (void)query_animation_descendants(scene,pending_cache,script_now);
            append_animation_phase(animation_phase,scene,frame_states,pending_cache,script_now,LayerAnimationPhase::display);
            used_animation=stage_displayed_animation_properties(animation_phase);
            prepare_animation_retirement(animation_phase);
            precheck_animation_publication(animation_phase);
        }
        const auto overlays=text_layers.draw_overlay_pages(unlayered_messages);
        bool needs_text_preparation = false;
        {
            for (const auto& root : message_roots)
                if ((scene.contains(root.first) || (homing_glyph && homing_glyph->scene.contains(root.first)))
                    && !text_layers.owner_ready_for_draw(root.second)) needs_text_preparation = true;
            for (const auto& page:overlays)
                if (!text_layers.owner_ready_for_draw(page.owner)) needs_text_preparation=true;
        }
        TextDrawPreparation preparation(text_layers, needs_text_preparation);
        const auto publish=[&](DrawList draw) {
            if (advance_animations) {
                precheck_animation_publication(animation_phase);
                commit_animation_publication(std::move(animation_phase));
                displayed_animation_properties.swap(used_animation);
            }
            return preparation.publish(std::move(draw));
        };
        const auto shader_scene = resolved_layer_shaders(scene, selected_states ? selected_states
            : (pending_cache ? &pending_layer_interactions : &layer_interactions));
        const auto& rendered_scene = shader_scene ? *shader_scene : scene;
        std::vector<DrawQuad> overlay;
        std::vector<SceneAttachment> overlay_attachments;
        auto policy = layer_scene_policy;
        if (snapshot) {
            auto composed = rule
                ? append_rule_transition_snapshot({width, height, clear, {}}, snapshot,
                    rule->mask, rule->step, rule->vague, policy.render)
                : append_transition_snapshot({width, height, clear, {}}, snapshot, alpha, policy.render);
            overlay = std::move(composed.commands);
        }
        if (rule) {
            const auto mask_bytes = rule->mask->values.capacity();
            if (mask_bytes >= policy.max_intermediate_bytes)
                throw std::length_error("transition rule retained target budget exceeded");
            policy.max_intermediate_bytes -= mask_bytes;
        }
        for (const auto& page:overlays) {
            if (project_message_hidden && !hide_uses_alpha && page.selected) continue;
            auto text = text_layers.owner_draw_list(page.owner, width, height);
            const auto icon_commands = text.commands.size();
            const auto presentation = message_presentations.find(page.owner);
            if (presentation != message_presentations.end()) {
                if (!presentation->second.properties.visible || (buffered_layers()
                    && (presentation->second.transform.scale.x <= 0 || presentation->second.transform.scale.y <= 0))) continue;
                Scene transformed;
                SceneNode node; node.properties = presentation->second.properties;
                transformed.create(1, std::move(node));
                text = transformed.flatten(width, height, {0, 0, 0, 0}, {{1, std::move(text.commands)}});
            }
            for (const auto& icon : text_layers.owner_wait_icon_draws(page.owner)) {
                if (icon.command_index > icon_commands || text.commands.size() != icon_commands)
                    throw std::logic_error("wait icon overlay draw position is invalid");
                auto attachment = wait_icon_attachment(page.owner, icon, width, height, true, &animation_phase);
                attachment.command_index += overlay.size();
                if (presentation != message_presentations.end()) {
                    const auto& properties = presentation->second.properties;
                    attachment.transform = compose_affine(properties.transform, attachment.transform);
                    attachment.tint = properties.tint;
                    attachment.tint.a *= properties.opacity;
                    if (attachment.clip)
                        attachment.clip = translated_text_clip(*attachment.clip, properties.transform);
                    if (properties.clip) attachment.clip = attachment.clip
                        ? std::optional<PixelRect>(intersect_pixels(*attachment.clip, *properties.clip)) : properties.clip;
                }
                overlay_attachments.push_back(std::move(attachment));
            }
            overlay.insert(overlay.end(), text.commands.begin(), text.commands.end());
        }
        if (unlayered_messages && backlog_previous_status && backlog_view) {
            if (!backlog_text_activity || backlog_text_activity->view.lock() != backlog_view
                || !actual_backlog_receiver_current(*backlog_text_activity))
                throw std::logic_error("Backlog menu draw lost its actual own overlay producer");
            auto quads = project_backlog_overlay(backlog_view->draw_quads(),
                backlog_text_activity->text_template->current, backlog_view->top());
            overlay.insert(overlay.end(),quads.begin(),quads.end());
        }
        if (unlayered_messages) for (const auto& outgoing : backlog_outgoing_text) {
            if (outgoing.root && rendered_scene.contains(*outgoing.root)) continue;
            auto quads = project_backlog_overlay(backlog_outgoing_commands(outgoing, width, height),
                                                outgoing.property);
            overlay.insert(overlay.end(), quads.begin(), quads.end());
        }
        const auto cover = candidate_avoid ? candidate_avoid : (unlayered_messages ? avoid_overlay : SurfaceCache::Image{});
        if (cover) {
            DrawQuad quad; quad.image = cover;
            quad.bounds = {0, 0, static_cast<double>(cover->width), static_cast<double>(cover->height)};
            overlay.push_back(std::move(quad));
        }
        const auto snapshot_bytes = snapshot ? snapshot->pixels.capacity() : 0;
        if (retained_snapshot_bytes >= policy.max_intermediate_bytes
            || snapshot_bytes >= policy.max_intermediate_bytes - retained_snapshot_bytes)
            throw std::length_error("transition retained target budget exceeded");
        const auto reserved = snapshot_bytes + retained_snapshot_bytes;
        if (retained_snapshot_bytes) {
            if (!policy.render.max_textures || retained_snapshot_bytes >= policy.render.max_texture_bytes)
                throw std::length_error("transition retained texture budget exceeded");
            --policy.render.max_textures;
            policy.render.max_texture_bytes -= retained_snapshot_bytes;
        }
        auto content = message_content(rendered_scene, width, height, true, pending_cache, &animation_phase);
        if (!overlay_attachments.empty())
            content.attachments.emplace(scene_root, std::move(overlay_attachments));
        if (!reserved)
            return publish(flatten_frame(rendered_scene, width, height, clear,
                                 content, overlay, pending_cache));
        validate_draw_list({width, height, clear, {}}, policy.render);
        const auto frame_bytes = std::size_t(width) * height * 4;
        if (frame_bytes > policy.max_intermediate_bytes - reserved)
            throw std::length_error("transition frame and retained target budget exceeded");
        policy.max_intermediate_bytes -= reserved;
        Scene budgeted(policy);
        budgeted.copy_from(rendered_scene, SceneRenderStateCopy::shared);
        // The snapshot is an ordinary final overlay here. Scene counts it with
        // every internal pass command/resource, even at alpha zero.
        return publish(flatten_frame(budgeted, width, height, clear,
            content, overlay, pending_cache));
    }
    DrawList published_scene_frame(unsigned width, unsigned height, Color clear) try {
        if (scene_transition) {
            auto& transition = *scene_transition;
            if (width != transition.width || height != transition.height)
                throw std::logic_error("active Scene transition requires its captured viewport");
            // Lua onEnterFrame can write next after the transition clock phase.
            // Display observes that write without advancing the owned tween.
            if (transition.next_properties_changed) {
                auto [frame, snapshot] = prepare_transition_refresh(transition, transition.alpha, transition.rule);
                transition.captured_frame = std::move(frame);
                transition.snapshot = std::move(snapshot);
                transition.next_properties_changed = false;
            }
            return ordinary_frame(layer_scene, width, height, clear,
                transition.snapshot, transition.alpha, 0, true, {}, transition.rule);
        }
        return ordinary_frame(layer_scene, width, height, clear);
    } catch (...) {
        rollback_bows_transition();
        throw;
    }
    void take_screenshot() {
        require_input_owner();
        const auto limits = layer_scene_policy.render;
        if (rebuild_options.capture_displayed_frame) {
            auto captured = rebuild_options.capture_displayed_frame(limits);
            if (captured) {
                const auto& frame = captured->frame;
                validate_draw_list({frame.width, frame.height, {0, 0, 0, 1}, {}}, limits);
                if (frame.pixels.size() != std::size_t(frame.width) * frame.height * 4
                    || !std::isfinite(captured->anchor_x) || !std::isfinite(captured->anchor_y))
                    throw std::invalid_argument("display capture returned invalid storage or anchors");
                if (frame.pixels.capacity() > limits.max_frame_bytes)
                    throw std::length_error("display capture exceeds the frame byte budget");
            }
            if (captured) retained_screenshot.emplace(std::move(*captured));
            else retained_screenshot.reset();
            return;
        }
        if (has_fullscreen_video()) throw std::logic_error("takess during fullscreen video is unsupported");
        if (!screen_dimensions) throw std::logic_error("takess requires configured screen dimensions");
        const auto width=static_cast<unsigned>(screen_dimensions->width);
        const auto height=static_cast<unsigned>(screen_dimensions->height);
        // Compatibility for embeddings without a completed display service.
        // Retain associated frame bytes; savess owns the later alpha conversion.
        const auto draw=published_scene_frame(width,height,{0,0,0,1});
        validate_draw_list(draw,limits);
        // Draw validation has bounded the dimensions and their RGBA byte product.
        const auto bytes=std::size_t(width)*height*4;
        auto frame=rebuild_options.transition_frame_renderer
            ? rebuild_options.transition_frame_renderer(draw,limits) : render_cpu(draw,limits);
        if(frame.width!=width || frame.height!=height || frame.pixels.size()!=bytes)
            throw std::invalid_argument("screenshot renderer returned an invalid frame shape or byte count");
        // A screenshot is an owned output frame, not an additional Scene texture.
        if(frame.pixels.capacity()>limits.max_frame_bytes)
            throw std::length_error("screenshot frame capacity exceeds frame byte budget");
        StageFrameCapture capture{std::move(frame),0,0};
        retained_screenshot.emplace(std::move(capture));
    }
    void refresh_frame_nodes(Scene& copied,LayerInteractionStates& states) const {
        // Both callers have just checked retained NEXT resources. Reuse the
        // Android descriptor check and admit actual replacements together.
        std::vector<SceneNodeUpdate> updates;
        for (const auto& item : layers.entries()) {
            const auto id = item.second.id;
            if (forked_layer_states.count(id) || !layer_scene.contains(id)) continue;
            if (!copied.matches_current_descriptor(id, layer_scene)) {
                if (updates.empty()) updates.reserve(copied.size());
                updates.push_back({id, project_bank_node(layer_scene.node(id), copied.node_readonly(id))});
            }
            states.at(id) = layer_interactions.at(id);
        }
        if (!updates.empty()) {
            auto edit = copied.stage_updates(updates);
            if (!copied.commit_edit(std::move(edit)))
                throw std::logic_error("transition Scene projection candidate became stale");
        }
    }
    DrawList next_frame(unsigned width, unsigned height, std::size_t retained_snapshot_bytes = 0,
                        bool unlayered_messages = false, bool display_media = false) const {
        auto policy = layer_scene_policy;
        if (retained_snapshot_bytes >= policy.max_intermediate_bytes)
            throw std::length_error("transition retained next target budget exceeded");
        policy.max_intermediate_bytes -= retained_snapshot_bytes;
        Scene next(policy);
        next.copy_from(pending_layer_scene, SceneRenderStateCopy::shared);
        auto states = pending_layer_interactions;
        refresh_frame_nodes(next,states);
        if (display_media) {
            display_emote_layers(next, states, true);
            display_layer_videos(next, states, unlayered_messages);
        }
        return ordinary_frame(next, width, height, {0, 0, 0, 0}, {}, 0, retained_snapshot_bytes,
                              unlayered_messages, {}, {}, true, &states);
    }
    static std::optional<SceneTransitionType> scene_transition_type(const ScriptTag& tag) {
        const auto type = tag.parameters.find("type");
        if (type == tag.parameters.end()) return {};
        if (type->second == "0") return SceneTransitionType::immediate;
        if (type->second == "1") return SceneTransitionType::crossfade;
        if (type->second == "2") return SceneTransitionType::rule;
        return {};
    }
    SceneTransitionRequest validate_scene_transition_request(const ScriptTag& tag, SceneTransitionType type) const {
        if (!screen_dimensions)
            throw std::logic_error("trans requires explicit embedding screen dimensions");
        const auto width = static_cast<unsigned>(screen_dimensions->width);
        const auto height = static_cast<unsigned>(screen_dimensions->height);
        validate_draw_list({width, height, {0, 0, 0, 0}, {}}, layer_scene_policy.render);
        if (type == SceneTransitionType::immediate) return {width, height, 0};
        const auto time = tag.parameters.find("time");
        const auto duration = time == tag.parameters.end() ? 0 : command_atoi(time->second);
        if (duration < 0) throw std::invalid_argument("trans requires nonnegative bounded time");
        const auto frame_bytes = std::size_t(width) * height * 4;
        if (frame_bytes > layer_scene_policy.max_intermediate_bytes / 3)
            throw std::length_error("transition capture and frame budget exceeded");
        return {width, height, static_cast<std::uint32_t>(duration)};
    }
    bool consume_scene_transition(const ScriptTag& tag) {
        // Rev3294 CommandTrans returns before reading its fields in debug skip.
        if (debug_skip_target) return true;
        const auto type = scene_transition_type(tag);
        if (!type) return true;
        require_input_owner();
        if (!buffered_layers() || editing_layer_state || loading_asb_program)
            throw std::logic_error("trans requires the ordinary current/next profile");
        const auto previous = script.status();
        // Native SetStatus retains the previous status and RewindStatus restores it.
        if (scene_transition || !script.started()
            || (previous != 0 && previous != 1 && previous != 3 && previous != 4)
            || (previous == 0 && (script.deadline() || script.sound_wait()
                || script.text_wait() != ScriptTextWait::none))
            || hide_previous_status)
            throw std::logic_error("trans requires an owned ordinary caret outside hide");
        // Pending listeners belong to the next owned Rewind. A replay in
        // progress still owns the caret and cannot be interrupted here.
        if (deferred_layer_events.replaying())
            throw std::logic_error("trans requires no deferred replay");
        const auto request = validate_scene_transition_request(tag, *type);
        SceneTransition staged;
        staged.width = request.width;
        staged.height = request.height;
        if (*type == SceneTransitionType::immediate) {
            // Evolution publishes immediately, then Execute observes the time
            // barrier in status 4. No visual transition owns this wait.
            const auto now = script_clock_recorded ? script_now : static_cast<std::uint32_t>(host->milliseconds());
            script.validate_step_clock(now);
            (void)next_frame(staged.width, staged.height, 0, true);
            publish_ordinary_layers();
            script.wait_timer(now, 0, now);
            input_controller.set_use_touch_hold(false);
            click_waiting = false;
            return true;
        }
        const auto input = tag.parameters.find("input");
        // Status 2 admits decide/skip. Exact input=2 selects that status
        // only when ordinary skip was already active at entry.
        staged.input = input == tag.parameters.end() || (input->second != "0"
            && (input->second != "2" || ordinary_skip_active(skip)));
        if (*type == SceneTransitionType::rule) {
            const auto path = tag.parameters.find("rule");
            const std::string_view rule = path == tag.parameters.end() ? std::string_view{} : path->second;
            const auto key = rule.empty() ? std::nullopt
                : magic_paths.resolve(script_path_utf8(rule, tag.string_charset));
            if (!key) {
                observe_runtime_diagnostic("transition_rule_unavailable", rule, "transition rule resource is unavailable", tag);
                return false;
            }
            std::shared_ptr<const RuleTransitionMask> mask;
            try {
                mask = load_rule_transition_mask(*resources, *key, staged.width, staged.height,
                                                 layer_image_limits, layer_scene_policy.render);
            } catch (const ImageLoadError& error) {
                if (error.code() == ImageLoadErrorCode::budget_exceeded
                    || error.code() == ImageLoadErrorCode::reentrant_access) throw;
                observe_runtime_diagnostic("transition_rule_unavailable", rule, error.what(), tag);
                return false;
            }
            const auto vague_text = tag.parameters.find("vague");
            const auto vague = vague_text == tag.parameters.end() ? 0 : command_atoi(vague_text->second);
            if (vague < 1 || static_cast<unsigned>(vague) > kMaxRuleTransitionVague)
                throw std::invalid_argument("type-2 trans requires positive vague within tween bounds");
            staged.rule = RuleTransitionDraw{std::move(mask), -vague, static_cast<unsigned>(vague)};
        }
        // Every actual Scene image/texture has an owned synchronous preparation.
        // These complete current/next/rule DrawList preflights validate real
        // dependencies and budgets. Unrelated cache jobs do not own this frame.
        staged.captured_frame = next_frame(staged.width, staged.height, 0, false, true);
        staged.snapshot = make_transition_snapshot(staged.captured_frame, layer_scene_policy.render,
            rebuild_options.transition_frame_renderer,rebuild_options.transition_surface_renderer);
        // Admission must also fit the later old/new snapshot refresh peak.
        (void)ordinary_frame(layer_scene, staged.width, staged.height, {0, 0, 0, 0},
                             staged.snapshot, 0, staged.snapshot->pixels.capacity(), true, {}, staged.rule);
        auto update = scene_transition_timeline.stage_schedule(1,
            {staged.rule ? LayerTweenProperty::left : LayerTweenProperty::alpha, LayerTweenEase::linear,
                staged.rule ? -static_cast<float>(staged.rule->vague) : 0.f,
                staged.rule ? 255.f + static_cast<float>(staged.rule->vague) : 255.f, request.duration, 0});
        if (!scene_transition_timeline.can_commit(update))
            throw std::logic_error("Scene transition admission was invalidated");
        script.enter_scene_transition(staged.input);
        if (!scene_transition_timeline.commit(std::move(update))) std::terminate();
        scene_transition = std::move(staged);
        input_controller.set_use_touch_hold(false);
        if (previous == 0) click_waiting = false;
        return true;
    }
    std::pair<DrawList, std::shared_ptr<const RgbaImage>> prepare_transition_refresh(
        const SceneTransition& live, float alpha, const std::optional<RuleTransitionDraw>& rule) const {
        const auto retained = live.snapshot->pixels.capacity();
        const auto frame_bytes = std::size_t(live.width) * live.height * 4;
        if (retained >= layer_scene_policy.max_intermediate_bytes
            || frame_bytes > (layer_scene_policy.max_intermediate_bytes - retained) / 2)
            throw std::length_error("transition refresh and frame budget exceeded");
        auto frame = next_frame(live.width, live.height, retained, false, true);
        auto snapshot = live.snapshot->pixels.content_available()
                && equivalent_transition_frame(live.captured_frame, frame)
            ? live.snapshot : make_transition_snapshot(frame, layer_scene_policy.render,
                rebuild_options.transition_frame_renderer,rebuild_options.transition_surface_renderer);
        (void)ordinary_frame(layer_scene, live.width, live.height, {0, 0, 0, 0},
                             snapshot, alpha, retained, true, {}, rule);
        return {std::move(frame), std::move(snapshot)};
    }
    void advance_scene_transition(std::uint32_t now, SceneTransitionAdvance reason) {
        if (!scene_transition) return;
        if (!script.scene_transition_active() || (script.status() != 2 && script.status() != 4))
            throw std::logic_error("Scene transition lost its owned caret");
        if (deferred_layer_events.replaying())
            throw std::logic_error("active trans does not support active deferred replay");
        const auto& live = *scene_transition;
        const bool input_finish = reason == SceneTransitionAdvance::decide;
        if (input_finish && script.status() != 2) return;
        auto update = input_finish ? scene_transition_timeline.stage_finish(1)
                                   : scene_transition_timeline.stage_advance(now);
        if (update.samples().size() != 1)
            throw std::logic_error("Scene transition lost its captured alpha track");
        const auto sample = update.samples().front();
        // Refresh from real next content after shared layer/text tweens. The
        // snapshot owns its pixels and does not alias either Scene's images.
        auto rule = live.rule;
        if (rule) rule->step = static_cast<int>(sample.value);
        // Rev3294 OnTransitionFinished performs Evolution before Display.
        // A completed ordinary crossfade displays its new CURRENT once.
        const bool publishes_before_display = sample.completed && !input_finish && native_command_returns()
            && !rule && !ordinary_skip_active(skip) && !bows_transition_rollback
            && !has_actual_group_domain() && !homing_glyph;
        std::pair<DrawList, std::shared_ptr<const RgbaImage>> refreshed;
        if (!publishes_before_display)
            refreshed = prepare_transition_refresh(live, sample.display_value, rule);
        auto& [captured_frame, snapshot] = refreshed;
        if (!scene_transition_timeline.can_commit(update))
            throw std::logic_error("Scene transition alpha reservation was invalidated");
        if (sample.completed) {
            // Keep the ticket/caret/overlay until the existing Scene publisher
            // succeeds. A BOWS load still owns its old Stage if the Group
            // publisher throws after publishing a prefix.
            publish_ordinary_layers();
            if (!scene_transition_timeline.commit(std::move(update))) std::terminate();
            script.finish_scene_transition();
            sync_touch_hold_from_status();
            scene_transition.reset();
            click_waiting = script.status() == 1;
            replay_deferred_layers();
            if (input_finish) variables.set("s.clickskip", std::int32_t{1});
            if (bows_transition_rollback) bows_transition_completed = true;
        } else {
            if (!scene_transition_timeline.commit(std::move(update))) std::terminate();
            scene_transition->snapshot.swap(snapshot);
            std::swap(scene_transition->captured_frame, captured_frame);
            scene_transition->rule = std::move(rule);
            scene_transition->alpha = sample.display_value;
            scene_transition->next_properties_changed = false;
        }
    }
    void edit_message_properties(const ScriptTag& tag, const LayerTreeEntry& target, BowsTextEnvelopes* bows_text) {
        for (const auto& field : tag.parameters)
            if (field.first == "draggable" || field.first == "dragarea" || field.first == "clickablethreshold"
                || field.first == "clip" || field.first == "intermediate_render" || field.first == "intermediate_render_mask"
                || field.first == "shader" || field.first == "shaderconstant" || field.first == "shadertexture")
                throw std::logic_error("message root pointer/link or intermediate properties are unsupported");
        const auto owner = message_roots.at(target.id);
        Scene next(layer_scene_policy), current(layer_scene_policy);
        // The edits below replace message descriptors and their envelopes.
        // This preparation does not reconfigure any intermediate target.
        next.copy_from(buffered_layers() ? pending_layer_scene : layer_scene, SceneRenderStateCopy::shared);
        current.copy_from(layer_scene, SceneRenderStateCopy::shared);
        auto tree = layers;
        auto current_tree = current_layers;
        auto events = buffered_layers() ? pending_layer_events : native_layer_events;
        auto states = buffered_layers() ? pending_layer_interactions : layer_interactions;
        auto current_states = layer_interactions;
        auto presentations = message_presentations;
        configure_layer_candidate_properties(tag, next, events, tree, states, nullptr, false, bows_text);
        auto properties = next.node(target.id).properties;
        auto transform = states.at(target.id).transform;
        presentations[owner] = {properties, transform};
        for (const auto& root : message_roots) {
            if (root.second != owner || !current.contains(root.first)) continue;
            auto node = current.node(root.first);
            const auto z = node.properties.z;
            const auto order = node.properties.sibling_name;
            const auto order_kind = node.properties.sibling_kind;
            node.properties = properties;
            node.properties.z = z; node.properties.sibling_name = order; node.properties.sibling_kind = order_kind;
            current.update(root.first, std::move(node));
            current_states.at(root.first).transform = transform;
            if (tag.parameters.count("alpha")) current_states.at(root.first).fade_alpha = states.at(target.id).fade_alpha;
            if (buffered_layers()) current_tree.set_anchor(root.first, transform.anchor);
        }
        auto event_publication = prepare_event_publication({&events});
        commit_event_publication(std::move(event_publication));
        if (buffered_layers()) {
            layer_scene.swap(current);
            pending_layer_scene.swap(next);
            current_layers.swap(current_tree);
            layer_interactions.swap(current_states);
            pending_layer_interactions.swap(states);
            pending_layer_events.swap(events);
        } else {
            layer_scene.swap(next);
            layer_interactions.swap(states);
            native_layer_events.swap(events);
        }
        layers.swap(tree);
        message_presentations.swap(presentations);
    }
    enum class LayerPublicationSource { stage_evolution, glyph_attachment };
    void publish_ordinary_layers(LayerPublicationSource source = LayerPublicationSource::stage_evolution) {
        ordinary_event_qualification.clear();
        // GlyphOn calls root GoNext directly; only Stage Evolution has the
        // debug-skip gate (pinned Rev3294 GlyphOn 0x6fbf28 and CommandFlip).
        if ((source == LayerPublicationSource::stage_evolution && debug_skip_target)
            || !layer_publication_pending) return;
        if (editing_layer_state) throw std::logic_error("flip during layer preparation is unsupported");
        std::vector<const void*> published;
        if(has_actual_group_domain()) {
        // A tree forest has at most one selected edge per child placement.
        // Bound all nested ordering vectors together before the first effect.
        admit_actual_projection_growth(true,true,layer_property_banks.size());
        admit_actual_metadata(actual_product(Scene::maximum_checkpoint_nodes*2,
            sizeof(const void*)+sizeof(std::shared_ptr<LayerOwnedChild>)+sizeof(SceneNodeId)));
        published.reserve(Scene::maximum_checkpoint_nodes*2);
        }
        // Only actual ordinary forest roots drive the true recursive consumer.
        // Their successful child prefix is already in LIVE CURRENT if a later
        // child/parent fails. Legacy and mixed families keep their original path.
        if(has_actual_group_domain()) {
            const auto visit=[&](const auto& self,SceneNodeId id,std::size_t depth)->void {
                if(depth>layer_scene_policy.max_depth)
                    throw std::length_error("actual Group forest exceeds its existing Scene depth bound");
                const auto binding=layer_property_banks.find(id);
                if(binding!=layer_property_banks.end()) if(const auto group=binding->second.actual_group()) {
                    publish_actual_group_next(group,published);return;
                }
                // The Scene creation producer owns actual sibling/sequence order.
                // Numeric 2 precedes 10 even when 10 was allocated first; an
                // actual subtree inside a legacy parent keeps this same order.
                for(const auto child:pending_layer_scene.children(id))self(self,child,depth+1);
            };
            for(const auto root:pending_layer_scene.children(scene_root))visit(visit,root,0);
        }
        Scene next(layer_scene_policy), current(layer_scene_policy);
        next.copy_from(pending_layer_scene,has_actual_group_domain()?SceneRenderStateCopy::shared:SceneRenderStateCopy::independent);
        auto states = pending_layer_interactions;
        auto registry = pending_layer_events;
        refresh_unforked_layer_values(next, registry, states, layers, UnforkedSceneAdmission::validated_copy);
        current.copy_from(next,has_actual_group_domain()?SceneRenderStateCopy::shared:SceneRenderStateCopy::independent);
        auto current_tree = layers;
        auto current_registry = registry;
        auto current_states = states;
        std::vector<SceneNodeId> retired;
        for (const auto& item : current_layers.entries())
            if (!next.contains(item.second.id)) retired.push_back(item.second.id);
        auto bindings=layer_property_banks;
        std::vector<LayerPropertyView> old_properties;
        old_properties.reserve(2*bindings.size());
        for (auto& bound:bindings) if (next.contains(bound.first)) {
            if(bound.second.actual_identity() && std::find(published.begin(),published.end(),bound.second.actual_identity())!=published.end()) continue;
            if (!bound.second.next_readonly().valid())
                throw std::logic_error("flip selected an unavailable property after failed copying");
            auto retired=bound.second.publish_next();
            if (retired.valid()) old_properties.push_back(std::move(retired));
        }
        prune_ordinary_property_bindings(bindings,current,next,old_properties);
        project_ordinary_property_cells(current,bindings,false);
        project_ordinary_property_cells(next,bindings,true);
        auto domain=prepare_actual_domain(bindings,current,next,current_registry,registry);
        auto properties=prepare_ordinary_property_publication({},std::move(old_properties),std::move(domain));
        auto publication=prepare_event_publication({&current_registry,&registry});
        auto output_owners=current.stage_preserve_output_owners(layer_scene);
        precheck_ordinary_property_publication(properties);
        commit_ordinary_property_publication(std::move(properties));
        commit_event_publication(std::move(publication));
        publish_ordinary_bindings(bindings);
        // Stale optional reuse falls back to the already prepared independent
        // output cells. The validated graph and property ordering are intact.
        (void)current.commit_preserve_output_owners(layer_scene,std::move(output_owners));
        layer_scene.swap(current);
        pending_layer_scene.swap(next);
        current_layers.swap(current_tree);
        native_layer_events.swap(current_registry);
        pending_layer_events.swap(registry);
        layer_interactions.swap(current_states);
        pending_layer_interactions.swap(states);
        clear_ordinary_forks();
        layer_input.erase_nodes(retired);
        layer_publication_pending = false;
        collect_message_roots();
    }
    struct MessageRootEdit {
        Scene scene;
        std::optional<SceneEdit> local_scene;
        LayerTree tree;
        LayerEventRegistry events;
        InteractionPlacement interactions;
        std::map<SceneNodeId, TextOwnerId> roots;
        std::vector<SceneNodeId> removed;
        std::optional<OrdinaryPropertyBindings> bindings;
        std::optional<LayerEventRegistry::EmptyRosterEdit> event_nodes;
        std::optional<LayerTree::PlacementEdit> placement;
        bool replace_event_bindings = true;
        OrdinaryPropertyPublication properties;
        explicit MessageRootEdit(SceneLimits limits) : scene(limits) {}
    };
    std::unique_ptr<MessageRootEdit> stage_message_root(const MessageRootChange& change,
                                                       const MessagePresentation& presentation) {
        auto edit = std::make_unique<MessageRootEdit>(layer_scene_policy);
        const auto& source=buffered_layers()?pending_layer_scene:layer_scene;
        const auto& events=buffered_layers()?pending_layer_events:native_layer_events;
        const auto remaining_events = remaining_event_publication_budget();
        const bool can_stage_subset = active_glyph.empty() && !homing_glyph
            && events.can_stage_publication_subset(nullptr, remaining_events, 0);
        if (!can_stage_subset) edit->events = events;
        const bool bindings_qualified = buffered_layers() && !homing_glyph
            && ordinary_event_qualification.reusable_raw_projection
            && ordinary_event_qualification.matches(ordinary_event_key());
        const auto needs_binding_domain = [&](const Scene& next, SceneNodeId removed, bool allow_qualified) {
            if (allow_qualified && bindings_qualified) {
                // The current version already proved the binding roster. A
                // leaf removed from NEXT may still be retained by CURRENT.
                return removed != scene_root && layer_property_banks.count(removed) != 0
                    && !layer_scene.contains(removed);
            }
            return std::any_of(layer_property_banks.begin(),layer_property_banks.end(),[&](const auto& row) {
                const auto id = row.first;
                return row.second.actual_group() || (!(buffered_layers() && layer_scene.contains(id))
                    && (id == removed || !next.contains(id))
                    && (!homing_glyph || !homing_glyph->scene.contains(id)));
            });
        };
        // Glyph detachment can need a complete unpublished name tree.
        if (buffered_layers() && active_glyph.empty() && !homing_glyph) {
            auto names = change.attach ? layers.prepare_replacement(change.name, presentation.transform.anchor)
                                       : layers.prepare_removal(change.name);
            if (names.result().outcome == LayerTreeReplaceOutcome::blocked_parent)
                throw std::invalid_argument("wrapped layer cannot be a path parent");
            if (!names.empty()) edit->placement.emplace(std::move(names));
        }
        LayerTreeChanges staged_names;
        if (!edit->placement) {
            edit->tree = layers;
            staged_names = change.attach ? edit->tree.stage_replace(change.name, presentation.transform.anchor)
                                         : edit->tree.stage_erase(change.name);
        }
        const auto& changes = edit->placement ? edit->placement->result().changes : staged_names;
        edit->removed = changes.removed_ids;
        const auto removed_leaf = changes.remove_roots.empty() ? scene_root : changes.remove_roots.front();
        const bool may_use_leaf_edit = can_stage_subset && buffered_layers()
            && changes.created.size() == (changes.leaf_id != scene_root ? 1u : 0u)
            && (removed_leaf == scene_root || (changes.removed_ids.size() == 1
                && changes.removed_ids.front() == removed_leaf
                && source.contains(removed_leaf) && source.children(removed_leaf).empty()));
        const bool leaf_needs_domain = may_use_leaf_edit && needs_binding_domain(source, removed_leaf, true);
        if (may_use_leaf_edit && !leaf_needs_domain) {
            edit->event_nodes = events.stage_empty_roster_edit(changes.removed_ids, changes.leaf_id, remaining_events);
        }
        if (edit->event_nodes) {
            // Keep the same owner admission and serial publication point.
            edit->events = events.stage_publication_subset(scene_root);
            edit->replace_event_bindings = false;
        } else {
            if (can_stage_subset) edit->events = events;
            edit->events.erase_nodes(changes.removed_ids);
        }
        const auto& live_states = buffered_layers() ? pending_layer_interactions : layer_interactions;
        auto& interactions = edit->interactions;
        interactions.local = edit->event_nodes.has_value();
        if (!interactions.local) {
            interactions.values = live_states;
            for (const auto id : changes.removed_ids) interactions.values.erase(id);
        }
        std::vector<SceneNewNode> created;
        for (const auto& entry : changes.created) {
            SceneNode node;
            LayerInteraction interaction;
            if (entry.id == changes.leaf_id) {
                node.properties = presentation.properties;
                interaction.transform = presentation.transform;
                node.logical_envelope = text_layers.owner_logical_envelope(change.owner, false);
                edit->roots[entry.id] = change.owner;
            }
            node.properties.z = entry.sibling;
            node.properties.sibling_name = entry.sibling_name;
            node.properties.sibling_kind = entry.sibling_kind;
            if (entry.id==changes.leaf_id) {
                if (!edit->event_nodes && !edit->events.attach(entry.id))
                    throw std::length_error("message root event identity capacity exceeded");
            } else {
                if (!edit->bindings) edit->bindings.emplace(layer_property_banks);
                const auto property = create_ordinary_property(*edit->bindings,entry.id,node,interaction,edit->events,
                    OrdinaryLayerProducer::plain_group,
                    entry.name.substr(entry.name.rfind('.')==std::string::npos?0:entry.name.rfind('.')+1));
                node.matrix_cache = property.value_readonly()->node.matrix_cache;
            }
            interactions.values.emplace(entry.id, std::move(interaction));
            created.push_back({entry.id, std::move(node), entry.parent});
        }
        interactions.prepare(live_states, edit->removed);
        // Admit the replaced bank after both the retired and the new placements
        // are known. The original bank remains live until the joint commit.
        if (edit->event_nodes && !edit->bindings && edit->placement)
            edit->local_scene = source.stage_local_structure(changes.remove_roots, created);
        if (!edit->local_scene) {
            edit->scene.prepare_bank_replacement(source,[](SceneNodeId){return true;},
                                                 std::move(created),changes.remove_roots);
            check_homing_scene_budget(edit->scene, homing_glyph.get());
        }
        std::vector<LayerPropertyView> retired_properties;
        const auto& projected_current=buffered_layers()?layer_scene:edit->scene;
        if (!edit->bindings && (may_use_leaf_edit ? leaf_needs_domain : needs_binding_domain(edit->scene, scene_root, false)))
            edit->bindings.emplace(layer_property_banks);
        std::unique_ptr<ActualDomainEdit> domain;
        if (edit->bindings) {
            prune_ordinary_property_bindings(*edit->bindings,projected_current,edit->scene,retired_properties);
            domain=prepare_actual_domain(*edit->bindings,projected_current,edit->scene,
                buffered_layers()?native_layer_events:edit->events,edit->events);
        }
        edit->properties=prepare_ordinary_property_publication({},std::move(retired_properties),std::move(domain));
        precheck_ordinary_property_publication(edit->properties);
        return edit;
    }
    void commit_message_root(MessageRootEdit& edit) noexcept {
        commit_ordinary_property_publication(std::move(edit.properties));
        if (edit.bindings) publish_ordinary_bindings(*edit.bindings);
        auto& live_events=buffered_layers()?pending_layer_events:native_layer_events;
        if (edit.event_nodes) live_events.commit_empty_roster_edit(*edit.event_nodes);
        else if (edit.replace_event_bindings) live_events.swap(edit.events);
        if (buffered_layers()) layer_publication_pending=true;
        auto& live=buffered_layers()?pending_layer_scene:layer_scene;
        auto& states=buffered_layers()?pending_layer_interactions:layer_interactions;
        if (edit.local_scene) {
            if (!live.commit_edit(std::move(*edit.local_scene))) std::terminate();
        } else live.swap(edit.scene);
        edit.interactions.commit(states, edit.removed);
        if (edit.placement) {
            if (!layers.commit_placement(std::move(*edit.placement))) std::terminate();
        } else layers.swap(edit.tree);
        if (!buffered_layers()) layer_input.erase_nodes(edit.removed);
        publish_map_entries(message_roots,edit.roots);
        for (auto id = forked_layer_states.begin(); id != forked_layer_states.end();) {
            if (!pending_layer_scene.contains(*id)) id = erase_ordinary_fork(id);
            else ++id;
        }
    }
    struct GlyphVisibilityEdit {
        enum class Kind { visibility, attach, detach, missing_holder };
        Kind kind = Kind::visibility;
        Scene current, next;
        std::optional<SceneEdit> current_update, next_update;
        bool replace_current = false, replace_next = false;
        LayerEventRegistry current_events, next_events;
        std::optional<LayerTree> next_tree;
        LayerInteractionStates next_states;
        LayerInteractionStates current_states;
        std::set<SceneNodeId> forked;
        std::shared_ptr<GlyphHomingState> holder;
        std::optional<TextWaitIconEdit> text;
        EventPublication event_publication;
        explicit GlyphVisibilityEdit(SceneLimits limits) : current(limits), next(limits) {}
    };
    void prepare_glyph_events(GlyphVisibilityEdit& edit) {
        edit.event_publication = prepare_event_publication({&edit.current_events,
            buffered_layers() ? &edit.next_events : nullptr,
            edit.holder ? &edit.holder->events : nullptr});
    }
    static std::vector<SceneCheckpointNode> retained_scene_nodes(
            const Scene& source, const RetainedLayerSubtree& tree, bool detached) {
        const auto checkpoint = source.export_checkpoint();
        std::set<SceneNodeId> ids;
        for (const auto& entry : tree.entries) ids.insert(entry.id);
        std::vector<SceneCheckpointNode> nodes;
        for (auto node : checkpoint.nodes) if (ids.count(node.id)) {
            // Checkpoints freeze scalar dimensions. A real homing transfer
            // instead keeps this bank's actual allocation owner and aliases.
            node.node.intermediate_allocation = source.node(node.id).intermediate_allocation;
            if (node.id == tree.entries.front().id)
                node.parent = detached ? scene_root : tree.entries.front().parent;
            nodes.push_back(std::move(node));
        }
        if (nodes.size() != tree.entries.size())
            throw std::logic_error("retained glyph tree and Scene identities disagree");
        return nodes;
    }
    std::unique_ptr<GlyphVisibilityEdit> stage_glyph_homing_on(
            std::string_view name, std::int32_t left, std::int32_t top) {
        if (!buffered_layers() || homing_glyph || editing_layer_state)
            throw std::logic_error("glyph homing requires the idle revision3294 layer owner");
        const auto target = layers.lookup(name);
        if (!target) return {};
        const auto destination = text_layers.actual_timeline().message_owner(
            text_layers.actual_timeline().selected_message());
        auto edit = std::make_unique<GlyphVisibilityEdit>(layer_scene_policy);
        edit->kind = GlyphVisibilityEdit::Kind::attach;
        edit->current.copy_from(layer_scene, SceneRenderStateCopy::isolated_targets);
        edit->current_events = native_layer_events;
        edit->current_states = layer_interactions;
        edit->next.copy_from(pending_layer_scene, SceneRenderStateCopy::isolated_targets);
        edit->next_events = pending_layer_events;
        edit->next_states = pending_layer_interactions;
        edit->next_tree.emplace(layers);
        edit->forked = forked_layer_states;
        refresh_unforked_layers(edit->next, edit->next_events, edit->next_states, *edit->next_tree);
        populate_scene_envelopes(edit->next, edit->next_states, anime, anime_images, false);
        auto retained = edit->next_tree->extract_existing_subtree(name);
        if (!retained) throw std::logic_error("glyph target disappeared during serial preparation");
        SceneContent extent_sources;
        for (const auto& entry : retained->entries)
            if (anime_images.count(entry.id) || video_layers.count(entry.id) || message_roots.count(entry.id))
                extent_sources.try_emplace(entry.id);
        // Actual media/animation owners now follow the same retained subtree.
        // Interactive producers and custom shader contexts remain unsupported;
        // known logical sources use the common Scene request resolver below.
        for (const auto& entry : retained->entries) {
            const auto message = message_roots.find(entry.id);
            if (message != message_roots.end() && (message->second == destination
                || text_layers.owner_has_wait_icon(message->second)))
                throw std::logic_error("glyph attachment would create a message draw cycle");
            const auto event = edit->next_events.state(entry.id);
            if (layer_input.has_bindings(entry.id) || (event && event->draggable)
                || edit->next_events.producer_active(entry.id))
                throw std::logic_error("interactive glyph attachments are unsupported");
            const auto node = edit->next.node(entry.id);
            if (node.shader || !edit->next_states.at(entry.id).shader.read().shader.empty())
                throw std::logic_error("homing glyph custom shader context is unsupported");
        }
        auto holder = std::make_shared<GlyphHomingState>(layer_scene_policy, retained->entries.size());
        holder->identity.root = target->id;
        holder->destination = destination;
        holder->tree = std::move(*retained);
        const auto original = edit->next.export_checkpoint();
        auto nodes = retained_scene_nodes(edit->next, holder->tree, true);
        for (const auto& entry : holder->tree.entries) {
            if (!holder->events.share_node_from(entry.id, edit->next_events))
                throw std::logic_error("glyph subtree has no event identity");
            holder->states.emplace(entry.id, edit->next_states.at(entry.id));
            if (!edit->forked.count(entry.id)) holder->unforked.insert(entry.id);
        }
        auto& state = holder->states.at(target->id);
        state.transform.position = {static_cast<double>(left), static_cast<double>(top)};
        for (auto& node : nodes) if (node.id == target->id) {
            node.node.properties.visible = true;
            assign_layer_transform(node.node,state.transform);
        }
        auto graph = holder->scene.stage_preserved_edit({}, nodes, original.next_sequence);
        if (!holder->scene.commit_edit(std::move(graph))) std::terminate();
        for (const auto& entry : holder->tree.entries)
            if (holder->scene.node(entry.id).intermediate.enabled)
                (void)holder->scene.query_intermediate_extent(entry.id, extent_sources);
        // Unforked root-current links still refer to the same object until the
        // next ordinary publication, including its newly assigned local pose.
        for (const auto id : holder->unforked) if (edit->current.contains(id)) {
            update_bank_node(edit->current, id, holder->scene.node(id));
            edit->current_states.at(id) = holder->states.at(id);
        }
        edit->next.remove(target->id);
        std::vector<SceneNodeId> removed;
        for (const auto& entry : holder->tree.entries) {
            removed.push_back(entry.id);
            edit->next_states.erase(entry.id);
            edit->forked.erase(entry.id);
        }
        edit->next_events.erase_nodes(removed);
        check_homing_scene_budget(edit->current, holder.get());
        check_homing_scene_budget(edit->next, holder.get());
        // The holder itself has no Surface. Child pixels/offsets do not turn
        // its native width query into an inferred visual bounding box.
        std::shared_ptr<const TextWaitIconHolder> lease(holder, &holder->identity);
        edit->text.emplace(text_layers.stage_wait_icon(destination, TextWaitIconLink{std::move(lease), 0}));
        edit->holder = std::move(holder);
        prepare_glyph_events(*edit);
        return edit;
    }
    enum class GlyphEventPreparation { standalone, joint_text_command };
    std::unique_ptr<GlyphVisibilityEdit> stage_glyph_visibility(
            std::string_view name, bool visible, const MessageRootEdit* root = nullptr,
            std::string_view additional_name = {},
            GlyphEventPreparation publication = GlyphEventPreparation::standalone) {
        if (name.empty() && additional_name.empty()) return {};
        if (editing_layer_state) throw std::logic_error("glyph visibility during layer preparation is unsupported");
        const auto& tree = root ? root->tree : layers;
        std::array<std::optional<LayerTreeEntry>, 2> targets{
            name.empty() ? std::nullopt : tree.lookup(name),
            additional_name.empty() ? std::nullopt : tree.lookup(additional_name)};
        if (!targets[0] && !targets[1]) return {};
        if (targets[0] && targets[1] && targets[0]->id == targets[1]->id) targets[1].reset();
        for (const auto& target : targets)
            if (target && (message_roots.count(target->id) || (root && root->roots.count(target->id))))
                throw std::logic_error("glyph on a message root requires unsupported text-link consumers");
        auto edit = std::make_unique<GlyphVisibilityEdit>(layer_scene_policy);
        const auto prepare = [&](const Scene& live, Scene& staged, std::optional<SceneEdit>& local,
                                 bool& replace, const LayerInteractionStates& states,
                                 LayerEventRegistry& events, const LayerEventRegistry& previous_events) {
            // Keep admission of the original bank ahead of event seeding.
            live.validate_retained_metadata();
            events = previous_events;
            std::vector<SceneNodeUpdate> updates;
            for (const auto& target : targets) {
                if (!target || !live.contains(target->id)) continue;
                auto node = live.node(target->id);
                const bool before = node.properties.visible;
                const auto& interaction = states.at(target->id);
                if (before == visible) continue;
                node.properties.visible = visible;
                // Only the single On target can seed a rollout. Configuring
                // two names hides both without seeding either callback.
                if (events.needs_visibility_seed(target->id, before, visible))
                    events.visibility_changed(target->id, before, visible,
                        native_layer_hit(target->id, &node, &interaction, &live, &states));
                updates.push_back({target->id,std::move(node)});
            }
            if (updates.empty()) return;
            if (!root) {
                local.emplace(live.stage_updates(updates));
                return;
            }
            // The root transaction will publish its bank first. Complete the
            // glyph update on a candidate with those same render holders.
            staged.copy_from(live, SceneRenderStateCopy::shared);
            auto update = staged.stage_updates(updates);
            if (!staged.can_commit_edit(update))
                throw std::logic_error("joint message glyph Scene edit became stale");
            if (!staged.commit_edit(std::move(update))) std::terminate();
            replace = true;
        };
        const bool root_replaces_current = root && !buffered_layers();
        prepare(root_replaces_current ? root->scene : layer_scene,
                edit->current, edit->current_update, edit->replace_current,
                root_replaces_current ? root->interactions.values : layer_interactions,
                edit->current_events, root_replaces_current ? root->events : native_layer_events);
        if (buffered_layers()) {
            prepare(root ? root->scene : pending_layer_scene,
                    edit->next, edit->next_update, edit->replace_next,
                    root ? root->interactions.values : pending_layer_interactions,
                    edit->next_events, root ? root->events : pending_layer_events);
        }
        if (!root && publication == GlyphEventPreparation::standalone) prepare_glyph_events(*edit);
        return edit;
    }
    void precheck_glyph_visibility(const GlyphVisibilityEdit* edit) const {
        if (!edit || edit->kind == GlyphVisibilityEdit::Kind::missing_holder) return;
        if ((edit->current_update && !layer_scene.can_commit_edit(*edit->current_update))
            || (edit->next_update && !pending_layer_scene.can_commit_edit(*edit->next_update)))
            throw std::logic_error("glyph Scene edit became stale");
        if (edit->text && !text_layers.can_commit_wait_icon(*edit->text))
            throw std::logic_error("glyph text attachment became stale");
        if (edit->event_publication.token &&
            !LayerEventRegistry::can_commit_publications(*edit->event_publication.token))
            throw std::logic_error("glyph event publication became stale");
    }
    void commit_glyph_visibility(GlyphVisibilityEdit* edit) noexcept {
        if (!edit) return;
        if (edit->kind == GlyphVisibilityEdit::Kind::missing_holder) return;
        commit_event_publication(std::move(edit->event_publication));
        if (edit->text && !text_layers.can_commit_wait_icon(*edit->text)) std::terminate();
        if (edit->text && !text_layers.commit_wait_icon(std::move(*edit->text))) std::terminate();
        if (edit->current_update) {
            if (!layer_scene.commit_edit(std::move(*edit->current_update))) std::terminate();
        } else if (edit->replace_current || edit->kind != GlyphVisibilityEdit::Kind::visibility) {
            layer_scene.swap(edit->current);
        }
        native_layer_events.swap(edit->current_events);
        if (buffered_layers()) {
            if (edit->next_update) {
                if (!pending_layer_scene.commit_edit(std::move(*edit->next_update))) std::terminate();
            } else if (edit->replace_next || edit->kind != GlyphVisibilityEdit::Kind::visibility) {
                pending_layer_scene.swap(edit->next);
            }
            pending_layer_events.swap(edit->next_events);
        }
        if (edit->next_tree) {
            layers.swap(*edit->next_tree);
            pending_layer_interactions.swap(edit->next_states);
            layer_interactions.swap(edit->current_states);
            publish_ordinary_forks(edit->forked);
            layer_publication_pending = true;
        }
        if (edit->kind == GlyphVisibilityEdit::Kind::attach) homing_glyph.swap(edit->holder);
        else if (edit->kind == GlyphVisibilityEdit::Kind::detach) homing_glyph.reset();
    }
    std::unique_ptr<GlyphVisibilityEdit> stage_glyph_off(const MessageRootEdit* root = nullptr,
            GlyphEventPreparation publication = GlyphEventPreparation::standalone) {
        if (active_glyph.empty()) return {};
        if (active_glyph_homing) {
            auto edit = std::make_unique<GlyphVisibilityEdit>(layer_scene_policy);
            if (!homing_glyph) {
                edit->kind = GlyphVisibilityEdit::Kind::missing_holder;
                return edit;
            }
            edit->kind = GlyphVisibilityEdit::Kind::detach;
            edit->holder = homing_glyph;
            edit->current.copy_from(layer_scene, SceneRenderStateCopy::isolated_targets);
            edit->current_events = native_layer_events;
            edit->current_states = layer_interactions;
            edit->next.copy_from(root ? root->scene : pending_layer_scene, SceneRenderStateCopy::isolated_targets);
            edit->next_events = root ? root->events : pending_layer_events;
            edit->next_states = root ? root->interactions.values : pending_layer_interactions;
            edit->next_tree.emplace(root ? root->tree : layers);
            edit->forked = forked_layer_states;
            edit->next_tree->restore_existing_subtree(homing_glyph->tree);
            const auto captured = homing_glyph->scene.export_checkpoint();
            auto nodes = retained_scene_nodes(homing_glyph->scene, homing_glyph->tree, false);
            for (auto& node : nodes) if (node.id == homing_glyph->identity.root)
                node.node.properties.visible = false;
            auto restore = edit->next.stage_preserved_edit({}, nodes, captured.next_sequence);
            if (!edit->next.commit_edit(std::move(restore))) std::terminate();
            for (const auto& entry : homing_glyph->tree.entries) {
                edit->next_states.emplace(entry.id, homing_glyph->states.at(entry.id));
                edit->next_events.share_node_from(entry.id, homing_glyph->events);
                if (!homing_glyph->unforked.count(entry.id)) edit->forked.insert(entry.id);
                if (homing_glyph->unforked.count(entry.id) && edit->current.contains(entry.id)) {
                    auto node = homing_glyph->scene.node(entry.id);
                    if (entry.id == homing_glyph->identity.root) node.properties.visible = false;
                    update_bank_node(edit->current, entry.id, std::move(node));
                    edit->current_states.at(entry.id) = homing_glyph->states.at(entry.id);
                }
            }
            if (text_layers.owner_has_wait_icon(homing_glyph->destination))
                edit->text.emplace(text_layers.stage_detach_wait_icon(homing_glyph->destination,
                    std::shared_ptr<const TextWaitIconHolder>(homing_glyph, &homing_glyph->identity)));
            if (!root && publication == GlyphEventPreparation::standalone) prepare_glyph_events(*edit);
            return edit;
        }
        return stage_glyph_visibility(active_glyph, false, root, {}, publication);
    }
    void commit_glyph_off(GlyphVisibilityEdit* edit) noexcept {
        commit_glyph_visibility(edit);
        if (edit && edit->kind == GlyphVisibilityEdit::Kind::missing_holder) return;
        active_glyph.clear();
        active_glyph_homing = false;
    }
    void finish_script_transfer() {
        touch_release.queued_wait.reset();
        // Jump/StackIn select the new caret before GlyphOff, without a
        // SetStatus or wait-out. Glyph preparation failure keeps that selection.
        click_waiting = false;
        sync_touch_hold_from_status();
        auto glyph = stage_glyph_off();
        precheck_glyph_visibility(glyph.get());
        commit_glyph_off(glyph.get());
    }
    void sync_touch_hold_from_status() noexcept {
        input_controller.set_use_touch_hold(script.status() == 1 && automode.allow);
    }
    void sync_return_input() noexcept {
        touch_release.queued_wait.reset();
        // StackOut restores the caller silently. RewindStatus shares the
        // same live permission/hold consumer without consuming notifications.
        click_waiting = script.status() == 1;
        sync_touch_hold_from_status();
    }
    void consume_glyph(const ScriptTag& tag) {
        require_input_owner();
        for (const auto& field : tag.parameters)
            if (field.first != "layer" && field.first != "rplayer" && field.first != "left"
                && field.first != "top" && field.first != "rpleft" && field.first != "rptop"
                && field.first != "homing" && !event_routing_field(tag, field.first))
                { if (!command_log_and_return) throw std::invalid_argument("unsupported glyph field: " + field.first); }
        const auto selected = text_layers.snapshot().text.selected;
        auto next = glyph_configurations;
        auto& config = next[selected];
        const auto layer = tag.parameters.find("layer");
        config.enabled = layer != tag.parameters.end();
        const auto copy_name = [](std::string& destination, const std::string& value) {
            if (value.size() > LayerTree::maximum_name_bytes || value.find('\0') != value.npos)
                throw std::invalid_argument("glyph layer name exceeds the bounded name domain");
            destination = value;
        };
        if (config.enabled) copy_name(config.layer, layer->second);
        const auto coordinate = [&](const char* name, std::int32_t& destination) {
            const auto field = tag.parameters.find(name);
            if (field != tag.parameters.end()) destination = lifecycle_int32_prefix(field->second);
        };
        coordinate("left", config.left); coordinate("top", config.top);
        const auto rp = tag.parameters.find("rplayer");
        if (rp == tag.parameters.end()) {
            config.rp_enabled = config.enabled; config.rp_layer = config.layer;
            config.rp_left = config.left; config.rp_top = config.top;
        } else {
            config.rp_enabled = true; copy_name(config.rp_layer, rp->second);
            coordinate("rpleft", config.rp_left); coordinate("rptop", config.rp_top);
        }
        const auto homing = tag.parameters.find("homing");
        if (homing != tag.parameters.end()) config.homing = homing->second != "0";
        const bool disable_future = std::all_of(tag.parameters.begin(), tag.parameters.end(),
            [&](const auto& field) { return event_routing_field(tag, field.first); });
        if (!active_glyph.empty() && (active_glyph_homing || config.homing) && !disable_future)
            throw std::logic_error("changing an active homing glyph configuration is unsupported");
        if (next.size() > FontState::maximum_messages) throw std::length_error("glyph configuration message budget exceeded");
        // Both names belong to one prepared bank edit; a second swap must not
        // restore the first icon's old visibility when rplayer differs.
        auto hide = stage_glyph_visibility(config.enabled ? std::string_view(config.layer) : std::string_view{},
            false, nullptr, config.rp_enabled ? std::string_view(config.rp_layer) : std::string_view{});
        precheck_glyph_visibility(hide.get());
        commit_glyph_visibility(hide.get());
        glyph_configurations.swap(next);
    }
    void show_ready_glyph() {
        if (!active_glyph.empty() || (script.status() != 1 && script.status() != 3)
            || script.deadline().value_or(0) != 0 || script.sound_wait() || script.text_wait() != ScriptTextWait::none
            || !text_layers.was_tween_finished()) return;
        const auto selected = text_layers.snapshot().text.selected;
        const auto found = glyph_configurations.find(selected);
        if (found == glyph_configurations.end()) return;
        const auto position = script.position();
        const auto block = script.program_block(position.file, position.index);
        const bool rp = block && block->name == "rp";
        const auto& config = found->second;
        if (!(rp ? config.rp_enabled : config.enabled)) return;
        auto name = rp ? config.rp_layer : config.layer;
        if (name.empty()) return;
        auto edit = config.homing ? stage_glyph_homing_on(name,
            rp ? config.rp_left : config.left, rp ? config.rp_top : config.top)
            : stage_glyph_visibility(name, true);
        // Missing next still captures the name. A later same-name creation does
        // not retry On until an actual Off clears this identity.
        precheck_glyph_visibility(edit.get());
        active_glyph.swap(name);
        active_glyph_homing = config.homing;
        commit_glyph_visibility(edit.get());
        if (edit && edit->kind == GlyphVisibilityEdit::Kind::attach) {
            // The holder/text link now owns the same subtree. Native GlyphOn
            // next publishes root GoNext, removing its previous draw link in
            // this call, and publishing unrelated pending root children too.
            // Keep this ordered publication separate from the earlier bounded
            // attachment preparation; a later publication failure retains its
            // already committed attachment prefix.
            publish_ordinary_layers(LayerPublicationSource::glyph_attachment);
        }
    }
    static std::optional<ScriptTag> prepare_utf8_text_view(const ScriptTag& raw) {
        engine_charset(static_cast<std::int32_t>(raw.string_charset));
        if (raw.string_charset == EngineCharset::utf8) return {};
        auto view = raw;
        const auto convert = [&](const char* field) {
            const auto found = view.parameters.find(field);
            if (found != view.parameters.end())
                found->second = engine_to_utf8(EngineCharset::cp932, found->second,
                    {16 * 1024, 16 * 1024});
        };
        if (raw.name == "print") convert("data");
        else if (raw.name == "ruby") convert("text");
        else if (raw.name == "font" || raw.name == "fontdefault") {
            convert("face"); convert("rubyface");
        }
        view.string_charset = EngineCharset::utf8;
        return view;
    }

    // Renderer offsets count UTF8 bytes. Preserve original CP932 spelling, including
    // duplicate codec aliases. Do not use FromUTF8 to synthesize a raw remainder.
    static std::size_t raw_accepted_prefix(const ScriptTag& raw, const ScriptTag& view,
                                           std::size_t accepted_utf8_bytes) {
        const auto original = raw.parameters.find("data");
        const auto converted = view.parameters.find("data");
        const std::string_view bytes = original == raw.parameters.end() ? std::string_view{} : original->second;
        const std::string_view utf8 = converted == view.parameters.end() ? std::string_view{} : converted->second;
        if (accepted_utf8_bytes > utf8.size()) throw std::invalid_argument("text charset accepted prefix exceeds source");
        if (accepted_utf8_bytes == utf8.size()) return bytes.size();
        const auto prefix = utf8.substr(0, accepted_utf8_bytes);
        // A split scalar rejects through the bounded raw-span scanner. Input here
        // is already the actual strict platform conversion result, not a guess.
        const auto characters = engine_string_length(EngineCharset::utf8, prefix, {16 * 1024,16 * 1024});
        const auto raw_prefix = engine_substring(EngineCharset::cp932, bytes, 0,
            static_cast<std::int32_t>(characters), {16 * 1024,16 * 1024});
        if (engine_to_utf8(EngineCharset::cp932, raw_prefix, {16 * 1024,16 * 1024}) != prefix)
            throw std::invalid_argument("text charset prefix does not map to the original raw source");
        return raw_prefix.size();
    }

    static void restore_raw_text_effects(const ScriptTag& raw, const ScriptTag& view,
                                         TextCommandEffects& effects) {
        const auto accepted = raw.name == "print"
            ? raw_accepted_prefix(raw, view, effects.accepted_bytes) : 0;
        if (effects.history) {
            effects.history = raw;
            if (raw.name == "print" && effects.disposition == TextPushDisposition::overflow)
                effects.history->parameters["data"] = raw.parameters.at("data").substr(0, accepted);
        }
        if (raw.name == "print") {
            for (auto& appended : effects.append)
                if (appended.name == "print") {
                    appended = raw;
                    appended.parameters["data"] = raw.parameters.at("data").substr(accepted);
                }
            effects.accepted_bytes = accepted;
        }
    }

    void consume_text_command(const ScriptTag& tag, bool record_history = true) {
        auto text_view = prepare_utf8_text_view(tag);
        const auto& command = text_view ? *text_view : tag;
        auto undo = RuntimeTextAccess::prepare_rollback(text_layers, command);
        try {
            auto effects = RuntimeTextAccess::apply(text_layers, command, {record_history, true}, undo);
            if (native_command_returns() && tag.name == "print" && effects.disposition != TextPushDisposition::accepted) {
                effects.overflowed = true;
                observe_runtime_diagnostic("text_layout_return", tag.source,
                    effects.disposition == TextPushDisposition::cannot_fit ? "text block cannot fit; ignored" : "message layer overflow", tag);
            }
            if (text_view) restore_raw_text_effects(tag, *text_view, effects);
            std::map<TextOwnerId, MessagePresentation> presentations;
            std::unique_ptr<MessageRootEdit> root;
            if (effects.root) {
                if (editing_layer_state)
                    throw std::logic_error("message root conversion during layer preparation is unsupported");
                const auto& change = *effects.root;
                const auto old = message_presentations.find(change.previous_owner);
                const auto& presentation = presentations.emplace(change.owner,
                    old == message_presentations.end() ? MessagePresentation{} : old->second).first->second;
                // A detached message can still change its owning text and
                // layout. Only a real placement change owns a Scene edit.
                if (change.attach || layers.lookup(change.name))
                    root = stage_message_root(change, presentation);
            }
            // One joint token publishes root and glyph event candidates. A
            // second standalone token would be stale after this joint commit.
            auto glyph = effects.glyph_off ? stage_glyph_off(root.get(),
                GlyphEventPreparation::joint_text_command) : nullptr;
            std::optional<CommandQueue> staged_commands;
            if (!effects.append.empty()) staged_commands.emplace(commands);
            std::optional<PendingHistoryEdit> history;
            decltype(bows_current_indent) staged_rule;
            const auto selected = text_layers.actual_timeline().selected_message();
            if (!replaying_bows_stage && (tag.name == "prohibit" || tag.name == "indent"))
                staged_rule.emplace(std::string(selected),tag);
            if (effects.clear_recorded_commands || effects.history) {
                history.emplace(prepare_pending_history(selected,
                    effects.history ? &*effects.history : nullptr, effects.clear_recorded_commands));
            }
            for (const auto& appended : effects.append) staged_commands->push(appended);
            if (root && root->event_nodes) {
                const auto& live_events = buffered_layers() ? pending_layer_events : native_layer_events;
                if (!live_events.can_commit_empty_roster_edit(*root->event_nodes)) {
                    // A holder outside this Runtime can advance the global
                    // snapshot stamp. Prepare the complete bank before writing.
                    root->events = live_events;
                    root->events.erase_nodes(root->removed);
                    const auto added = root->event_nodes->replacement_id();
                    if (added != scene_root && !root->events.attach(added))
                        throw std::length_error("message root event identity capacity exceeded");
                    root->event_nodes.reset();
                    root->replace_event_bindings = true;
                }
            }
            auto event_publication = prepare_event_publication({root ? &root->events : nullptr,
                glyph ? &glyph->current_events : nullptr,
                glyph && buffered_layers() ? &glyph->next_events : nullptr});
            if (root && root->placement) layers.prepare_placement_commit(*root->placement);
            if (root && root->local_scene && !pending_layer_scene.can_commit_edit(*root->local_scene))
                throw std::logic_error("local message placement became stale");
            precheck_glyph_visibility(glyph.get());
            // Selection and print overflow each write a single variable.
            // VariableStore::set leaves its bank intact on failure, so make
            // this write after staging and before the nonthrowing commits.
            if (effects.current_message_layer)
                variables.set("s.current_message_layer", std::move(*effects.current_message_layer));
            else if (effects.overflowed)
                variables.set("s.overflowed", std::int32_t{1});
            commit_event_publication(std::move(event_publication));
            if (staged_commands) commands = std::move(*staged_commands);
            if (history) commit_pending_history(*history);
            publish_map_entries(tag.name=="prohibit"?bows_current_prohibit:bows_current_indent,staged_rule);
            if (root) commit_message_root(*root);
            if (effects.root) {
                publish_map_entries(message_presentations, presentations);
                collect_message_roots();
            }
            if (effects.glyph_off) {
                commit_glyph_off(glyph.get());
            }
        } catch (...) {
            if (!text_layers.rollback(std::move(undo))) std::terminate();
            throw;
        }
    }
    template<class Map>
    static void publish_map_entries(Map& current,Map& prepared) noexcept {
        // Keys compare with the engine's nonthrowing string/integer comparator.
        static_assert(std::is_nothrow_swappable_v<typename Map::mapped_type>);
        while (!prepared.empty()) {
            auto item=prepared.extract(prepared.begin());
            auto result=current.insert(std::move(item));
            if (!result.inserted) std::swap(result.position->second,result.node.mapped());
        }
    }
    struct PendingHistoryEdit {
        PendingHistory::iterator cleared;
        PendingHistoryPage* existing = nullptr;
        PendingHistoryPage appended;
        PendingHistory new_page;
        std::size_t total_bytes;
    };
    PendingHistoryEdit prepare_pending_history(std::string_view selected, const ScriptTag* block,
            const std::optional<std::string>& clear = {}) {
        PendingHistoryEdit edit{clear ? pending_history.find(*clear) : pending_history.end(),
                                nullptr, {}, {}, pending_history_bytes};
        const bool removes_page = edit.cleared != pending_history.end();
        if (removes_page) edit.total_bytes -= edit.cleared->second.bytes;
        if (!block) return edit;
        const auto added = validate_tag(*block);
        const auto found = pending_history.find(selected);
        if (found != pending_history.end() && found != edit.cleared) edit.existing = &found->second;
        if (selected.size() > 256 || (!edit.existing
                && pending_history.size() - removes_page >= FontState::maximum_messages))
            throw std::length_error("pending history exceeds its message-key budget");
        constexpr std::size_t page_limit = 256 * 1024;
        constexpr std::size_t total_limit = 4 * 1024 * 1024;
        const auto page_bytes = edit.existing ? edit.existing->bytes : 0;
        if (page_bytes > page_limit || added > page_limit - page_bytes
            || edit.total_bytes > total_limit || added > total_limit - edit.total_bytes
            || (edit.existing && edit.existing->tags.size() >= 1024))
            throw std::length_error("pending text history exceeds page budget");

        // Prepare an owning list node even when the destination already exists.
        // Publication only links the node, including on platforms where moving
        // a ScriptTag can allocate its parameter map.
        auto& destination = edit.existing ? edit.appended
            : edit.new_page.try_emplace(std::string(selected)).first->second;
        destination.tags.push_back(*block);
        destination.bytes = added;
        edit.total_bytes += added;
        return edit;
    }
    void commit_pending_history(PendingHistoryEdit& edit) noexcept {
        if (edit.cleared != pending_history.end()) pending_history.erase(edit.cleared);
        if (edit.existing) {
            edit.existing->tags.splice(edit.existing->tags.end(), edit.appended.tags);
            edit.existing->bytes += edit.appended.bytes;
        }
        pending_history.merge(edit.new_page);
        pending_history_bytes = edit.total_bytes;
    }
    void consume_voice(const ScriptTag& tag) {
        require_input_owner();
        auto history = prepare_pending_history(text_layers.snapshot().text.selected, &tag);
        if (tag.name == "voice") {
            (void)backlog_voice_request(tag, true);
            auto command = tag; command.name = "seplay";
            play_sound(command, true, &tag); // Execute once; retain the original CommandVoice source.
        }
        commit_pending_history(history);
    }
    static constexpr std::size_t maximum_text_manager_owners = 4096;
    void prepare_text_manager_registration() {
        for (auto it = text_manager_owners.begin(); it != text_manager_owners.end();)
            if (it->expired()) it = text_manager_owners.erase(it); else ++it;
        if (text_manager_owners.size() >= maximum_text_manager_owners)
            throw std::length_error("actual Text manager container registry exceeded its bound");
        text_manager_owners.reserve(text_manager_owners.size() + 1);
        if (text_manager_owners.capacity() > maximum_text_manager_owners)
            throw std::length_error("actual Text manager retained registry capacity exceeded its bound");
    }
    void retire_internal_text_service_leases() noexcept {
        // Replaced Runtime bookkeeping releases only its own handles. A held
        // View/row/voice keeps the actual container unchanged; never Leave/Clear
        // or Finish an external object to make the service owner collectible.
        backlog_view.reset(); backlog_roots.clear(); backlog_root_activities.clear();
        backlog_text_activity.reset(); backlog_outgoing_text.clear(); hide_text_activity.reset();
        backlog_preparing_activity.reset(); backlog_preparing_view.reset();
        backlog_previous_status.reset(); backlog_menu_owner = 0;
    }
    bool has_external_text_service_leases() const noexcept {
        if (primary_text_owner.use_count() > 1) return true;
        for (const auto& weak : text_manager_owners) {
            const auto owner = weak.lock();
            if (owner && owner.get() != primary_text_owner.get()) return true;
        }
        return false;
    }
    void register_text_manager_owner(const std::shared_ptr<TextLayers>& owner) {
        if (!owner) throw std::invalid_argument("Text manager registration requires its actual container");
        for (auto it = text_manager_owners.begin(); it != text_manager_owners.end();) {
            const auto held = it->lock();
            if (!held) it = text_manager_owners.erase(it);
            else {
                if (held.get() == owner.get()) return;
                ++it;
            }
        }
        if (text_manager_owners.size() >= maximum_text_manager_owners)
            throw std::length_error("actual Text manager container cohort exceeds its bounded registry");
        text_manager_owners.emplace_back(owner);
    }
    std::size_t text_manager_cohort_bound() const {
        std::size_t count = 1 + text_manager_owners.size();
        if (count > maximum_text_manager_owners)
            throw std::length_error("actual Text manager source registry exceeds its cohort bound");
        if (runtime_owner) for (const auto& old : runtime_owner->retired_slot_owners_) {
            const auto next = 1 + old->text_manager_owners.size();
            if (next > maximum_text_manager_owners - count)
                throw std::length_error("actual Text manager retained cohort descriptors exceed their bound");
            count += next;
        }
        return count;
    }
    std::vector<std::shared_ptr<TextLayers>> capture_text_manager_cohort(std::size_t additional = 0) const {
        const auto bound = text_manager_cohort_bound();
        if (additional > maximum_text_manager_owners - bound)
            throw std::length_error("actual Text candidate cohort descriptor bound exceeded");
        std::vector<std::shared_ptr<TextLayers>> cohort;
        cohort.reserve(bound + additional);
        if (cohort.capacity() > maximum_text_manager_owners)
            throw std::length_error("actual Text manager cohort capacity exceeds its bound");
        const auto include = [&](std::shared_ptr<TextLayers> owner) {
            if (owner && std::none_of(cohort.begin(), cohort.end(),
                    [&](const auto& existing) { return existing.get() == owner.get(); }))
                cohort.push_back(std::move(owner));
        };
        const auto include_runtime = [&](const Impl& owner) {
            include(owner.primary_text_owner);
            for (const auto& weak : owner.text_manager_owners) include(weak.lock());
        };
        include_runtime(*this);
        if (runtime_owner) for (const auto& old : runtime_owner->retired_slot_owners_) include_runtime(*old);
        return cohort;
    }
    void admit_actual_text_cohort(const std::vector<std::shared_ptr<TextLayers>>& candidates = {},
                                 std::size_t reserved_clone_metadata = 0) const {
        const auto maximum = slot_options ? slot_options->preparation_bytes
                                          : RuntimeSlotOptions{}.preparation_bytes;
        SlotPreparationCredit credit{maximum};
        credit.charge(reserved_clone_metadata);
        credit.charge(text_manager_owners.capacity() * sizeof(std::weak_ptr<TextLayers>));
        credit.charge(backlog_outgoing_text.capacity() * sizeof(BacklogOutgoingText));
        credit.charge(layer_property_owners->stats().total_metadata_bytes);
        credit.charge(backlog.byte_count());
        const auto array = [&](std::size_t count, std::size_t stride) {
            if (count > credit.available() / stride)
                throw std::length_error("actual Backlog descriptor capacity exceeds joint preparation credit");
            credit.charge(count * stride);
        };
        const auto view_bound = backlog_roots.size() + 2;
        if (view_bound > 2 * Scene::maximum_checkpoint_nodes + 2)
            throw std::length_error("actual Backlog View registry exceeds its source bound");
        array(view_bound, sizeof(const BacklogView*));
        std::vector<const BacklogView*> views; views.reserve(view_bound);
        if (views.capacity() > view_bound) throw std::length_error("Backlog View inventory capacity exceeded");
        const auto view_metadata = [&](const std::shared_ptr<BacklogView>& view) {
            if (!view || std::find(views.begin(), views.end(), view.get()) != views.end()) return;
            credit.charge(view->retained_metadata_bytes()); views.push_back(view.get());
        };
        view_metadata(backlog_view); view_metadata(backlog_preparing_view);
        for (const auto& root : backlog_roots) view_metadata(root.second);
        const auto activity_metadata = [&](const std::shared_ptr<BacklogTextActivity>& activity) {
            if (!activity) return;
            credit.charge(sizeof(BacklogTextActivity)); credit.charge(activity->source_name.capacity());
            if (activity->text_template) {
                credit.charge(sizeof(BacklogActualTextTemplate));
                for (const auto& bank : activity->text_template->directional) array(bank.capacity(), sizeof(TextAlphaTween));
            }
        };
        activity_metadata(backlog_text_activity);
        if (backlog_preparing_activity != backlog_text_activity) activity_metadata(backlog_preparing_activity);
        for (const auto& bank : backlog_directional) array(bank.capacity(), sizeof(TextAlphaTween));
        // This call-only visitor reads the real stored nodes. It never invokes
        // wire admission, snapshots a graph, replaces a ui_content descriptor,
        // or samples a Source/renderer. Common resource owners keep their own
        // ingress/allocator limits; this is declared retained-value accounting.
        const auto node_bound = layer_scene.size() + pending_layer_scene.size();
        if (node_bound > 2 * Scene::maximum_checkpoint_nodes)
            throw std::length_error("actual Backlog Scene union exceeds its admitted node bound");
        array(node_bound, sizeof(SceneNode));
        constexpr std::size_t identity_vectors = 6; // Two mask reference sites per node.
        array(node_bound, identity_vectors * sizeof(const void*));
        std::vector<const void*> sources, masks, envelopes, shaders, programs;
        for (auto* identities : {&sources, &masks, &envelopes, &shaders, &programs}) {
            const auto capacity = identities == &masks ? 2 * node_bound : node_bound;
            identities->reserve(capacity);
            if (identities->capacity() > capacity)
                throw std::length_error("actual Backlog resource identity scratch exceeds its reservation");
        }
        const auto once = [](auto& identities, const auto* owner) {
            if (!owner || std::find(identities.begin(), identities.end(), owner) != identities.end()) return false;
            if (identities.size() == identities.capacity())
                throw std::length_error("actual Backlog resource identity sites exceed their node bound");
            identities.push_back(owner); return true;
        };
        PortableImageLimits image_limits;
        // Reserve the common catalog's bounded descriptor domain before any
        // owning image copy. Its existing count/value validation stays intact.
        credit.charge(image_limits.max_metadata_bytes);
        array(image_limits.max_images, sizeof(const RgbaImage*));
        array(image_limits.max_images + node_bound, sizeof(const void*));
        std::vector<const RgbaImage*> image_owners;
        std::vector<const void*> pixel_owners;
        image_owners.reserve(image_limits.max_images);
        pixel_owners.reserve(image_limits.max_images + node_bound);
        if (image_owners.capacity() > image_limits.max_images
            || pixel_owners.capacity() > image_limits.max_images + node_bound)
            throw std::length_error("actual Backlog pixel identity scratch exceeds its reservation");
        PortableImageCapture images(image_limits);
        const auto image = [&](const std::shared_ptr<const RgbaImage>& owned) {
            if (!owned || std::find(image_owners.begin(), image_owners.end(), owned.get()) != image_owners.end()) return;
            if (image_owners.size() == image_limits.max_images)
                throw std::length_error("actual Backlog common image catalog count exceeded");
            if (once(pixel_owners, owned.get())) {
                credit.charge(sizeof(RgbaImage)); credit.charge(owned->pixels.capacity());
            }
            // The catalog owns an independent RGBA value while actual owners
            // remain retained. Credit that copy before PortableImageCapture::add.
            credit.charge(owned->pixels.capacity());
            const auto id = images.add(owned);
            const auto capacity = images.images().images.at(static_cast<std::size_t>(id - 1)).pixels.capacity();
            if (capacity > owned->pixels.capacity()) credit.charge(capacity - owned->pixels.capacity());
            image_owners.push_back(owned.get());
        };
        const auto node = [&](SceneNodeId, const SceneNode& actual) {
            credit.charge(actual.properties.sibling_name.capacity()); image(actual.image);
            if (actual.source_owner && once(sources, actual.source_owner.get())) {
                // These concrete final-owner queries only observe stored byte
                // capacities/identity. No rgba_image/sample/virtual supplier.
                credit.charge(actual.source_owner->metadata_bytes());
                if (once(pixel_owners, actual.source_owner->pixel_backing_identity()))
                    credit.charge(actual.source_owner->pixel_bytes());
            }
            if (actual.logical_envelope && once(envelopes, actual.logical_envelope.get())) {
                credit.charge(sizeof(SceneLogicalEnvelope));
                array(actual.logical_envelope->objects.capacity(), sizeof(SceneLogicalEnvelopeObject));
            }
            for (const auto& mask : {actual.ordinary_mask, actual.intermediate.mask})
                if (mask && once(masks, mask.get())) {
                    credit.charge(sizeof(OrdinaryMaskImage)); credit.charge(mask->values.capacity());
                    credit.charge(mask->retained_source_bytes);
                    credit.charge(mask->requested_resource.capacity()); credit.charge(mask->resolved_resource.capacity());
                }
            if (actual.shader && once(shaders, actual.shader.get())) {
                credit.charge(sizeof(LayerShaderDrawBinding));
                array(actual.shader->constants.capacity(), sizeof(LayerShaderConstant));
                array(actual.shader->textures.capacity(), sizeof(LayerShaderTexture));
                if (actual.shader->program && once(programs, actual.shader->program.get())) {
                    const auto& program = actual.shader->program->source;
                    credit.charge(sizeof(LayerShaderProgram)); credit.charge(program.id.capacity());
                    credit.charge(program.resource.capacity()); credit.charge(program.fragment.capacity());
                }
                for (const auto& constant : actual.shader->constants) {
                    credit.charge(constant.name.capacity()); array(constant.values.capacity(), sizeof(float));
                }
                for (const auto& texture : actual.shader->textures) {
                    credit.charge(texture.name.capacity()); credit.charge(texture.resource.capacity()); image(texture.image);
                }
            }
            // Actual intermediate allocation/output owners retain the existing
            // Scene renderer and Group resource budget; no private layout or
            // external getter is invented for this Backlog inventory.
        };
        credit.charge(sizeof(node));
        credit.charge(sizeof(std::function<void(SceneNodeId, const SceneNode&)>));
        const std::function<void(SceneNodeId, const SceneNode&)> visit = node;
        layer_scene.visit_owned_nodes(visit); pending_layer_scene.visit_owned_nodes(visit);
        const auto cohort_bound = text_manager_cohort_bound();
        if (candidates.size() > maximum_text_manager_owners - cohort_bound)
            throw std::length_error("actual Backlog Text candidate descriptors exceed their bound");
        array(cohort_bound + candidates.size(), sizeof(std::shared_ptr<TextLayers>));
        auto cohort = capture_text_manager_cohort(candidates.size());
        if (cohort.capacity() > maximum_text_manager_owners)
            throw std::length_error("actual Backlog Text candidate capacity exceeds its bound");
        for (const auto& owner : candidates)
            if (owner && std::none_of(cohort.begin(), cohort.end(),
                    [&](const auto& existing) { return existing.get() == owner.get(); })) cohort.push_back(owner);
        for (const auto& owner : cohort) {
            const auto helper = owner->retained_inventory_bound();
            const auto before_helper = credit.charged;
            credit.charge(helper.transient_metadata_upper_bound);
            const auto inventory = owner->retained_inventory();
            if (inventory.transient_metadata_bytes > helper.transient_metadata_upper_bound)
                throw std::length_error("actual Text inventory exceeded its precredited helper capacity");
            if (inventory.unobserved_children)
                throw std::logic_error("advanced Backlog admission cannot observe this custom Text child graph");
            credit.charged = before_helper;
            credit.charge(inventory.metadata_payload_bytes);
            credit.charge(inventory.transient_metadata_bytes);
            for (const auto& retained : inventory.images) image(retained);
            credit.charged -= inventory.transient_metadata_bytes;
        }
    }
    void reserve_actual_text_clone_peak(const std::shared_ptr<TextLayers>& source) const {
        if (!source) throw std::invalid_argument("actual Backlog clone needs its retained source container");
        const auto maximum = slot_options ? slot_options->preparation_bytes
                                          : RuntimeSlotOptions{}.preparation_bytes;
        SlotPreparationCredit transient{maximum};
        const auto helper = source->retained_inventory_bound();
        transient.charge(helper.transient_metadata_upper_bound);
        const auto inventory = source->retained_inventory();
        if (inventory.unobserved_children)
            throw std::logic_error("advanced Backlog clone source has unobserved custom Text children");
        if (inventory.transient_metadata_bytes > helper.transient_metadata_upper_bound)
            throw std::length_error("actual Backlog clone source inventory exceeded its helper reservation");
        // This inventory still exists during the joint preflight. Its actual
        // retained descriptor capacity is credited along with the new clone.
        transient.charged = 0; transient.charge(inventory.metadata_payload_bytes);
        transient.charge(inventory.transient_metadata_bytes);
        admit_actual_text_cohort({source}, transient.charged);
    }
    void advance_text_manager_cohort(std::uint32_t now) {
        // One normal Execute phase owns one frozen strong cohort. Actual
        // containers, rather than their repeating local Message IDs, dedupe it.
        // Template/rows/OUT/external VoiceRequest leases use this same registry.
        const auto cohort = capture_text_manager_cohort();
        for (const auto& owner : cohort) {
            const auto& timeline = owner->actual_timeline();
            const auto clock = timeline.manager_clock();
            const bool active = owner.get() == primary_text_owner.get()
                || std::any_of(text_manager_owners.begin(), text_manager_owners.end(),
                    [&](const auto& weak) { return weak.lock().get() == owner.get(); });
            // A loaded primary resumes its saved clock. Retired dependency
            // containers keep their real later clock/readable state until the
            // existing manager Now reaches it. Never rewrite either clock.
            if (!active && clock && std::uint64_t(now) < *clock) continue;
            if (timeline.has_manager_activity()) owner->advance(now);
        }
        collect_backlog_outgoing_text();
    }
    void refresh_backlog_views() const {
        // Owned menus keep their entry snapshot. Ordinary attached views use
        // current captured pages with the template selected by their last bind.
        if (backlog_previous_status || restoring_bows_transaction) return;
        for (const auto& item : backlog_roots)
            if (layer_scene.contains(item.first) || (buffered_layers() && pending_layer_scene.contains(item.first))
                || (homing_glyph && homing_glyph->scene.contains(item.first)))
                (void)item.second->refresh(backlog);
    }
    bool actual_backlog_receiver_current(const BacklogTextActivity& activity) const {
        if (!runtime_owner || runtime_owner->impl_.get() != this || retired || restore_preparing
            || !activity.text_template || !activity.receiver || !activity.message
            || !layer_property_owners->owns(activity.text_template->current)
            || !activity.text_template->current.same_owner(activity.text_template->pending)
            || activity.text_template->commonprops != layer_property_owners
            || activity.receiver->actual_timeline().property_factory() != layer_property_owners
            || activity.receiver->actual_timeline().message_owner(
                activity.receiver->actual_timeline().selected_message()) != activity.message) return false;
        if (activity.source_preparing && (primary_text_owner != activity.source
            || !activity.source->message_is_current(activity.source_name, activity.source_message,
                                                     activity.source_layered))) return false;
        if (activity.root) {
            const auto found = backlog_roots.find(*activity.root);
            const auto selected = activity.view.lock();
            const auto banks = layer_property_banks.find(*activity.root);
            if (!selected || found == backlog_roots.end() || found->second != selected
                || banks == layer_property_banks.end() || !banks->second.current_only()
                || !banks->second.current().same_owner(activity.text_template->current)
                || !banks->second.next_readonly().same_owner(activity.text_template->pending)
                || (!layer_scene.contains(*activity.root)
                    && (!buffered_layers() || !pending_layer_scene.contains(*activity.root)))) return false;
        }
        return true;
    }
    std::shared_ptr<BacklogTextActivity> prepare_actual_backlog_text() {
        const auto source = primary_text_owner;
        const auto state = source->snapshot();
        const auto name = backlog_message_layer_configured ? backlog_message_layer : state.text.selected;
        const auto owner = source->actual_timeline().message_owner(name);
        auto activity = std::make_shared<BacklogTextActivity>();
        activity->source = source; activity->source_message = owner; activity->source_name = name;
        activity->source_layered = state.layered.at(name);
        LayerPropertyValue wrapper;
        const auto presentation = message_presentations.find(owner);
        if (presentation != message_presentations.end()) {
            wrapper.node.properties = presentation->second.properties;
            wrapper.transform = presentation->second.transform;
        }
        for (const auto& root : message_roots) if (root.second == owner && layer_scene.contains(root.first)) {
            if (activity->source_root) throw std::logic_error("Backlog source has more than one current logical root");
            activity->source_root = root.first; wrapper.node = layer_scene.node(root.first);
            const auto properties = layer_interactions.find(root.first);
            if (properties != layer_interactions.end()) {
                wrapper.transform = properties->second.transform;
                wrapper.color_multiply = static_cast<std::uint32_t>(properties->second.color_multiply);
            }
        }
        if (wrapper.node.logical_envelope
            && wrapper.node.logical_envelope->kind != SceneLogicalEnvelopeKind::text_current_page)
            throw std::logic_error("Backlog source has an unrelated specialized content owner");
        wrapper.node.logical_envelope.reset(); // New Backlog content replaces the qualified source Text descriptor.
        if (wrapper.node.kind != SceneNodeKind::group
            || wrapper.node.bounds.x || wrapper.node.bounds.y || wrapper.node.bounds.width || wrapper.node.bounds.height
            || wrapper.node.image || wrapper.node.source_owner || wrapper.node.source || wrapper.node.requested_source
            || wrapper.node.source_rectangle || wrapper.node.requested_source_rectangle
            || wrapper.node.shader || wrapper.node.ordinary_mask || wrapper.node.intermediate.mask
            || wrapper.node.has_intermediate_allocation_state())
            throw std::logic_error("actual Backlog overlay wrapper requires its plain scalar property source");
        auto cell = layer_property_owners->create(std::move(wrapper));
        LayerPropertyBanks wrapper_banks(cell, true);
        auto text_template = std::make_shared<BacklogActualTextTemplate>();
        text_template->current = wrapper_banks.current(); text_template->pending = wrapper_banks.next_readonly();
        text_template->commonprops = layer_property_owners; text_template->current_only = true;
        text_template->directional = backlog_directional;
        text_template->font_baseline = BacklogFontBaselineScope::project_full_stack;
        const auto source_current = [&] {
            if (!runtime_owner || runtime_owner->impl_.get() != this || retired
                || primary_text_owner != source || !source->message_is_current(name, owner, activity->source_layered))
                return false;
            if (activity->source_root) {
                const auto selected = message_roots.find(*activity->source_root);
                if (!layer_scene.contains(*activity->source_root) || selected == message_roots.end()
                    || selected->second != owner) return false;
            }
            return layer_property_owners->owns(cell);
        };
        reserve_actual_text_clone_peak(source);
        prepare_text_manager_registration();
        auto shadow = source->fork_owner(owner);
        register_text_manager_owner(shadow);
        admit_actual_text_cohort({source, shadow});
        if (!source_current()) throw std::logic_error("actual Backlog source changed during true Text fork");
        // Original Bridge template preparation: clear the actual clone, without
        // advancing or finishing the external source. Native Build(true)+0xc
        // field parity is a separate evidence scope.
        auto clear = shadow->stage_clear_selected({});
        if (!source_current() || !shadow->can_commit_clear(clear) || !shadow->commit_clear(std::move(clear)))
            throw std::logic_error("actual Backlog shadow Clear lost its source qualification");
        text_template->shadow = shadow;
        text_template->message = shadow->actual_timeline().message_owner(shadow->actual_timeline().selected_message());
        reserve_actual_text_clone_peak(shadow);
        prepare_text_manager_registration();
        auto receiver = shadow->fork_owner(text_template->message);
        register_text_manager_owner(receiver);
        admit_actual_text_cohort({source, shadow, receiver});
        if (!source_current()) throw std::logic_error("actual Backlog source changed during empty row fork");
        activity->message = receiver->actual_timeline().message_owner(receiver->actual_timeline().selected_message());
        activity->receiver = std::move(receiver); activity->text_template = std::move(text_template);
        validate_backlog_actual_template(*activity->text_template);
        return activity;
    }
    static PreparedBacklogRecordedPage actual_backlog_recorded_page(const BacklogPage& source) {
        PreparedBacklogRecordedPage value; value.page = source;
        value.baseline = source.native_fonts
            ? BacklogFontBaselineScope::supplied_history_deque : BacklogFontBaselineScope::project_full_stack;
        for (auto& block : value.page.tags)
            if (auto utf8 = prepare_utf8_text_view(block)) block = std::move(*utf8);
        return value;
    }
    std::shared_ptr<BacklogView> make_backlog_view(BacklogViewMode mode) {
        if (!screen_dimensions) throw std::logic_error("backlog view requires an explicit logical Stage viewport");
        if (backlog_preparing_activity || backlog_preparing_view)
            throw std::logic_error("Backlog retry requires retirement of its incomplete actual Enter producer");
        if (!backlog.size()) return {};
        auto activity = prepare_actual_backlog_text();
        const auto producer = [this, activity](const BacklogActualTextTemplate& value,
                const BacklogPage& source, const BacklogPageBuildRequest& request) {
            if (!actual_backlog_receiver_current(*activity))
                throw std::logic_error("actual Backlog lazy row lost its Runtime/template qualification");
            reserve_actual_text_clone_peak(value.shadow);
            prepare_text_manager_registration();
            auto row = value.shadow->fork_owner(value.message);
            register_text_manager_owner(row);
            auto qualified = *activity; qualified.receiver = row;
            qualified.message = row->actual_timeline().message_owner(row->actual_timeline().selected_message());
            const auto recheck = [this, &qualified] { return actual_backlog_receiver_current(qualified); };
            auto rendered = produce_backlog_actual_row_into(value, row, qualified.message,
                BacklogActualRowOperation::enter, actual_backlog_recorded_page(source), request, recheck);
            admit_actual_text_cohort({value.shadow, row});
            return rendered;
        };
        auto view = std::make_shared<BacklogView>(
            bind_backlog_actual_template(activity->text_template, producer), BacklogViewLimits{},
            activity->text_template);
        activity->view = view;
        view->bind_position(activity->text_template->current, layer_property_owners);
        if (mode == BacklogViewMode::pages) {
            auto consumer = std::make_shared<BacklogActualRowConsumer>();
            consumer->text_template = activity->text_template; consumer->receiver = activity->receiver;
            consumer->message = activity->message;
            consumer->recheck = [this, activity] { return actual_backlog_receiver_current(*activity); };
            consumer->prepare_page = [](const BacklogPage& page) { return actual_backlog_recorded_page(page); };
            view->bind_actual_row_consumer(std::move(consumer));
        }
        auto options = backlog_scroll_options;
        options.mode = mode; options.viewport = {0,0,screen_dimensions->width,screen_dimensions->height};
        backlog_preparing_activity = activity; backlog_preparing_view = view;
        // Keep the real owning prefix if G's Clear/Build/Assign or admission
        // fails. No fake Script residency or retry/rollback is published.
        if (!view->enter(backlog, options)) {
            backlog_preparing_activity.reset(); backlog_preparing_view.reset(); return {};
        }
        admit_actual_text_cohort({activity->text_template->shadow, activity->receiver});
        activity->source_preparing = false;
        backlog_text_activity = std::move(activity);
        backlog_preparing_activity.reset(); backlog_preparing_view.reset();
        return view;
    }
    void collect_backlog_outgoing_text() {
        for (auto it = backlog_outgoing_text.begin(); it != backlog_outgoing_text.end();) {
            if (!it->owner || it->owner->was_clear_tween_finished()) it = backlog_outgoing_text.erase(it);
            else ++it;
        }
    }
    std::vector<DrawQuad> backlog_outgoing_commands(const BacklogOutgoingText& value,
                                                   unsigned width, unsigned height) const {
        if (!value.owner) return {};
        return value.owner->actual_timeline().owner_draw_list(value.message, width, height).commands;
    }
    static bool backlog_render_style(const LayerRenderStyle& style) noexcept {
        return style.mode != LayerBlendMode::normal || style.color_key || style.mask_vague != -1
            || style.mask_step || style.negative || style.grayscale;
    }
    static std::vector<DrawQuad> project_backlog_overlay(std::vector<DrawQuad> quads,
                                                        const LayerPropertyView& cell, float top = 0) {
        if (!cell.valid()) throw std::logic_error("Backlog overlay has no actual own position cell");
        const auto value = cell.snapshot(); const auto& node = value.node;
        const auto& properties = node.properties;
        if (!properties.visible || !properties.transform_active) return {};
        if (node.intermediate.enabled || node.intermediate.mask || node.image || node.source_owner || node.shader)
            throw std::logic_error("Backlog own overlay requires its plain retained content producer");
        // View placement already adds its Top. Compose the actual own cell once
        // in local coordinates, using the same transform supplied to voice input.
        const auto transform = compose_affine(properties.transform, {1,0,0,1,0,-top});
        for (auto& quad : quads) {
            quad.transform = compose_affine(transform, quad.transform);
            quad.tint = {quad.tint.r * properties.tint.r, quad.tint.g * properties.tint.g,
                quad.tint.b * properties.tint.b,
                quad.tint.a * properties.tint.a * std::clamp(properties.opacity, 0.0, 1.0)};
            if (quad.clip) quad.clip = translated_text_clip(*quad.clip, transform);
            if (properties.clip) quad.clip = quad.clip
                ? std::optional<PixelRect>(intersect_pixels(*quad.clip, *properties.clip)) : properties.clip;
            if (backlog_render_style(node.style)) {
                if (backlog_render_style(quad.style))
                    throw std::logic_error("nested Backlog overlay render styles are unsupported");
                quad.style = node.style;
            }
        }
        return quads;
    }
    static std::shared_ptr<const SceneLogicalEnvelope> backlog_envelope(const BacklogView& view) {
        auto envelope = std::make_shared<SceneLogicalEnvelope>();
        envelope->kind = SceneLogicalEnvelopeKind::ui_content;
        envelope->objects = view.logical_objects();
        return envelope;
    }
    bool backlog_position_in_scene(SceneNodeId id, const BacklogView& view) const noexcept {
        const auto found = layer_property_banks.find(id);
        return found != layer_property_banks.end() && found->second.current_only()
            && found->second.current().same_owner(view.bound_position());
    }
    void project_actual_backlog_positions(Scene& scene,
            LayerInteractionStates* states = nullptr) const {
        for (const auto& binding : backlog_roots) {
            if (!scene.contains(binding.first)) continue;
            const auto& view = *binding.second;
            const auto& existing = scene.node_readonly(binding.first);
            Affine2D next_transform = existing.properties.transform;
            std::optional<LayerTransformState> transform;
            if (backlog_position_in_scene(binding.first, view)) {
                const auto position = view.bound_position().snapshot();
                next_transform = position.node.properties.transform;
                transform = position.transform;
            }
            // Scroll/SetTop and materialized rows belong to the actual View.
            // Reading their completed projection neither replays Ready nor
            // advances Text clocks or the held matrix/cache publication cells.
            auto next_envelope = backlog_envelope(view);
            if (!same_affine(existing.properties.transform, next_transform)
                || !same_logical_envelope(existing.logical_envelope, next_envelope)) {
                auto node = scene.node(binding.first);
                node.properties.transform = next_transform;
                node.logical_envelope = std::move(next_envelope);
                scene.update(binding.first, std::move(node));
            }
            if (states && transform) {
                const auto state = states->find(binding.first);
                if (state != states->end()) state->second.transform = *transform;
            }
        }
    }
    void project_actual_backlog_positions() {
        project_actual_backlog_positions(layer_scene, &layer_interactions);
        if (buffered_layers()) project_actual_backlog_positions(pending_layer_scene, &pending_layer_interactions);
    }
    Affine2D backlog_transform(const Scene& scene, SceneNodeId id) const {
        auto transform = scene.node(id).properties.transform;
        const auto backlog_owner = backlog_roots.find(id);
        if (backlog_owner != backlog_roots.end() && backlog_position_in_scene(id, *backlog_owner->second))
            transform = compose_affine(transform, {1,0,0,1,0,-backlog_owner->second->top()});
        for (auto node = id; node != scene_root; node = scene.parent(node)) {
            if (scene.node(node).properties.clip)
                throw std::logic_error("backlog Scene frame-clip input is unsupported");
            const auto parent = scene.parent(node);
            if (parent != scene_root) transform = compose_affine(scene.node(parent).properties.transform,transform);
        }
        if (transform.a != 1 || transform.b != 0 || transform.c != 0 || transform.d != 1)
            throw std::logic_error("backlog Scene clip projection currently supports translation only");
        return transform;
    }
    std::vector<DrawQuad> backlog_content(const Scene& scene, SceneNodeId id, const BacklogView& view) const {
        const auto transform = backlog_transform(scene,id);
        auto quads = view.draw_quads();
        if (backlog_position_in_scene(id, view)) for (auto& quad : quads)
            quad.transform = compose_affine({1,0,0,1,0,-view.top()}, quad.transform);
        for (auto& quad : quads) if (quad.clip) quad.clip = translated_text_clip(*quad.clip,transform);
        return quads;
    }
    void collect_backlog_roots() noexcept {
        for (auto it = backlog_roots.begin(); it != backlog_roots.end();) {
            if (!layer_scene.contains(it->first) && (!buffered_layers() || !pending_layer_scene.contains(it->first))
                && (!homing_glyph || !homing_glyph->scene.contains(it->first))) {
                if (backlog_bound_root == it->first) { backlog_bound_root.reset(); backlog_view.reset(); }
                backlog_root_activities.erase(it->first);
                it = backlog_roots.erase(it);
            } else ++it;
        }
    }
    bool bind_backlog_layer(const ScriptTag& tag) {
        if (backlog_previous_status) throw std::logic_error("backloglayer cannot replace an owned menu view");
        if (backlog_layer_name.empty()) throw std::logic_error("backloglayer bind requires an owned id selection");
        if (editing_layer_state || loading_asb_program || scene_transition)
            throw std::logic_error("backlog binding during layer preparation/loading/transition is unsupported");
        struct Guard { bool& active; explicit Guard(bool& value) : active(value) { active=true; }
            ~Guard() { active=false; } } guard(editing_layer_state);
        auto view = make_backlog_view(BacklogViewMode::scroll);
        if (!view) return false;
        auto retained = backlog_roots;
        auto bindings = layer_property_banks;
        auto tree = layers;
        auto events = buffered_layers() ? pending_layer_events : native_layer_events;
        auto states = buffered_layers() ? pending_layer_interactions : layer_interactions;
        Scene scene(layer_scene_policy);
        scene.copy_from(buffered_layers() ? pending_layer_scene : layer_scene);
        if (buffered_layers()) refresh_unforked_layers(scene,events,states,tree);
        PreparedLyc prepared; prepared.name=backlog_layer_name;
        prepared.node.logical_envelope = backlog_envelope(*view);
        auto installation = tag; installation.parameters["id"] = backlog_layer_name;
        SceneNodeId installed = scene_root; std::vector<SceneNodeId> retired;
        if (!install_prepared_layer(installation,std::move(prepared),scene,events,tree,states,
                                    &installed,&retired,false,&bindings)) return false;
        const auto activity = backlog_text_activity;
        if (!activity || activity->view.lock() != view)
            throw std::logic_error("bound Backlog lacks its exact prepared actual template");
        auto& wrapper_banks = bindings.at(installed);
        const auto current_wrapper = wrapper_banks.current();
        // This newly installed BackLog wrapper's policy is explicitly currentOnly.
        // It has never been published/forked; reuse its actual holder/cell rather
        // than copying equal scalar properties into a second alias.
        wrapper_banks = LayerPropertyBanks(current_wrapper, true);
        // Enter has already selected the real scroll Top. Seed this newly
        // created, unpublished wrapper's same cell before bind_position reads
        // it; a fresh default y=0 must not replace the selected bottom page.
        auto initial_position = current_wrapper.snapshot();
        initial_position.transform.position.y = view->top();
        initial_position.node.properties.transform = compose_layer_transform(initial_position.transform);
        auto initial_position_edit = layer_property_owners->prepare({{current_wrapper,initial_position}});
        if (!layer_property_owners->can_commit(initial_position_edit))
            throw std::logic_error("new Backlog wrapper position changed before binding");
        scene.update(installed, initial_position.node);
        states.at(installed).transform = initial_position.transform;
        if (!layer_property_owners->commit(std::move(initial_position_edit))) std::terminate();
        activity->text_template->current = wrapper_banks.current();
        activity->text_template->pending = wrapper_banks.next_readonly();
        view->bind_position(activity->text_template->current, layer_property_owners);
        validate_backlog_actual_template(*activity->text_template);
        retained.emplace(installed,view);
        auto activities=backlog_root_activities;activities.emplace(installed,activity);
        SceneContent content;
        for (const auto& owner : retained) if (scene.contains(owner.first))
            content.emplace(owner.first,backlog_content(scene,owner.first,*owner.second));
        const auto renderer = std::dynamic_pointer_cast<SceneIntermediateRenderer>(rebuild_options.layer_gpu_renderer);
        auto* const retain = (buffered_layers() ? next_raster_cache : current_raster_cache).get();
        scene.preflight(1, 1, {0,0,0,0}, content, {}, {}, retain, renderer);
        std::vector<LayerPropertyView> retired_properties;
        prune_ordinary_property_bindings(bindings,buffered_layers() ? layer_scene : scene,
                                        scene,retired_properties);
        auto domain=prepare_actual_domain(bindings,buffered_layers()?layer_scene:scene,scene,
            buffered_layers()?native_layer_events:events,events);
        auto property_publication=prepare_ordinary_property_publication({},std::move(retired_properties),std::move(domain));
        auto event_publication=prepare_event_publication({&events});
        precheck_ordinary_property_publication(property_publication);
        commit_ordinary_property_publication(std::move(property_publication));
        commit_event_publication(std::move(event_publication));
        if (buffered_layers()) {
            pending_layer_scene.swap(scene); pending_layer_events.swap(events);
            pending_layer_interactions.swap(states); layer_publication_pending=true;
        } else { layer_scene.swap(scene); native_layer_events.swap(events); layer_interactions.swap(states); }
        layers.swap(tree); publish_ordinary_bindings(bindings); backlog_roots.swap(retained);
        backlog_root_activities.swap(activities);
        backlog_bound_root=installed; backlog_view=std::move(view);
        activity->root=installed;
        if (!buffered_layers()) layer_input.erase_nodes(retired);
        collect_message_roots(); return true;
    }
    void consume_backlog_layer(const ScriptTag& tag) {
        require_input_owner();
        if (backlog_previous_status) throw std::logic_error("backloglayer mutation during the owned menu is unsupported");
        const auto request = parse_backlog_layer_request(tag);
        if (request.id) backlog_layer_name = *request.id;
        if (request.write) backlog.set_write_mode(*request.write);
        if (request.include_font) backlog.set_include_font(*request.include_font);
        if (request.bind) {
            if (*request.bind) (void)bind_backlog_layer(tag);
            else {
                if (!backlog_layer_name.empty()) edit_ordinary_layer({"lydel",{{"id",backlog_layer_name}},tag.source,tag.line});
                backlog_view.reset(); backlog_bound_root.reset();
            }
        }
        refresh_backlog_views();
        const auto range = backlog_view ? backlog_view->display_pages() : std::pair<std::int32_t,std::int32_t>{-1,-1};
        if (request.clear && range.first == -1) backlog.clear();
        auto next = variables;
        for (const auto& output : request.outputs) {
            switch (output.first) {
            case BacklogLayerQuery::page_size: next.set(output.second,static_cast<std::int32_t>(backlog.size())); break;
            case BacklogLayerQuery::display_minimum: next.set(output.second,range.first); break;
            case BacklogLayerQuery::display_maximum: next.set(output.second,range.second); break;
            case BacklogLayerQuery::scroll_minimum:
                next.set(output.second,backlog_view ? static_cast<std::int32_t>(backlog_view->scroll_minimum()) : 0); break;
            case BacklogLayerQuery::page_annotation:
            case BacklogLayerQuery::page_offset:
                if (!request.page || *request.page < 0 || static_cast<std::size_t>(*request.page) >= backlog.size()) break;
                if (output.first == BacklogLayerQuery::page_annotation)
                    next.set(output.second,backlog.page(static_cast<std::size_t>(*request.page))->annotation);
                else {
                    if (!backlog_view) throw std::logic_error("backlog page offset requires actual rendered geometry");
                    const auto offset=backlog_view->page_offset(static_cast<std::size_t>(*request.page));
                    if (!offset) throw std::logic_error("newly appended backlog page has no rendered offset until rebind");
                    next.set(output.second,static_cast<std::int32_t>(*offset));
                }
                break;
            }
        }
        variables=std::move(next);
        // Native command queries precede these three margin setters.
        auto options=backlog_scroll_options;
        if (request.margin_top) options.margin_top=*request.margin_top;
        if (request.margin_middle) options.margin_middle=*request.margin_middle;
        if (request.margin_bottom) options.margin_bottom=*request.margin_bottom;
        if (request.margin_top || request.margin_middle || request.margin_bottom) {
            if (backlog_view) backlog_view->set_margins(options.margin_top,options.margin_middle,options.margin_bottom);
            backlog_scroll_options=options;
        }
    }
    void fade_backlog_layer(std::string_view name, bool show) {
        // The native helper resolves NEXT by name once. Missing/non-wrapper
        // targets have no effect; replacement names never inherit old tracks.
        if (name.empty()) return;
        const auto target = layers.lookup(name);
        if (!target) return;
        auto& scene = buffered_layers() ? pending_layer_scene : layer_scene;
        const auto& states = buffered_layers() ? pending_layer_interactions : layer_interactions;
        if (!scene.contains(target->id) || !states.count(target->id)) return;
        if (message_roots.count(target->id) || sliders.count(target->id) || backlog_roots.count(target->id)
            || has_bound_animation(target->id) || video_layers.count(target->id))
            throw std::logic_error("Backlog fade requires an ordinary wrapper with its actual shared property binding");
        const float restore = states.at(target->id).fade_alpha;
        auto owners=layer_tween_owners;
        const auto target_key=layer_tween_owner_key(target->id,owners);
        auto cancel = layer_timeline.stage_cancel(target_key);
        auto targets = layer_tween_targets;
        for (auto it = targets.begin(); it != targets.end();)
            if (!cancel.owns_target(*it)) it = targets.erase(it); else ++it;
        if (!layer_timeline.commit(std::move(cancel)))
            throw std::logic_error("Backlog layer cancellation lost its owning reservation");
        layer_tween_targets.swap(targets); prune_layer_tween_continuations();
        if (show) {
            LayerDirectPropertyUpdate initial; initial.alpha = 0; initial.visible = true;
            set_layer_direct_properties(name, initial);
        }
        LayerTweenRequest request;
        request.property = LayerTweenProperty::alpha; request.normalized_alpha = true;
        const auto binding = layer_property_banks.find(target->id);
        const auto alpha = binding != layer_property_banks.end()
            ? binding->second.current().snapshot().node.properties.opacity
            : layer_scene.contains(target->id) ? layer_scene.node(target->id).properties.opacity
                                              : scene.node(target->id).properties.opacity;
        request.from = show ? 0 : static_cast<float>(alpha);
        request.to = show ? restore : 0; request.duration_ms = 1000;
        auto update = layer_timeline.stage_schedule(target_key, request);
        auto endpoint = update.samples(); endpoint.front().value = request.to; endpoint.front().display_value = request.to;
        (void)prepare_layer_tween_scenes(endpoint,&owners);
        auto staged = prepare_layer_tween_scenes(update.samples(),&owners);
        targets = layer_tween_targets; targets.insert(target_key);
        publish_layer_tween(std::move(update), *staged, targets);
    }
    void transition_backlog_presentation(bool restore) {
        for (const auto& layer : backlog_hide_layers) fade_backlog_layer(layer, restore);
        const auto receiver = primary_text_owner;
        receiver->apply({restore ? "linkenable" : "linkdisable", {}, {}, -1}, {false, false});
        (void)receiver->transition_alpha_effect(restore);
        if (!runtime_owner || runtime_owner->impl_.get() != this || retired || primary_text_owner != receiver)
            throw std::logic_error("Backlog presentation lost its actual selected Text receiver");
        if (!restore) {
            auto glyph = stage_glyph_off();
            precheck_glyph_visibility(glyph.get());
            commit_glyph_off(glyph.get());
        }
        const auto icon = backlog_icons.find(receiver->actual_timeline().selected_message());
        if (icon != backlog_icons.end() && icon->second.enabled)
            fade_backlog_layer(icon->second.layer, !restore);
    }
    void consume_backlog_configuration(const ScriptTag& tag) {
        const auto request=parse_backlog_menu_request(tag);
        if (backlog_previous_status) throw std::logic_error("backlog reconfiguration during its owned menu is unsupported");
        auto icons = backlog_icons;
        const std::string selected(text_layers.actual_timeline().selected_message());
        auto& icon = icons[selected];
        if (icons.size() > FontState::maximum_messages)
            throw std::length_error("backlog per-message icon budget exceeded");
        icon.enabled = request.icon_layer.has_value();
        if (request.icon_layer) icon.layer = *request.icon_layer;
        auto flags = request.store_configuration; flags.parameters.erase("clear");
        backlog.apply_configuration(flags);
        if (request.message_layer) {
            (void)RuntimeTextAccess::ensure_message(text_layers, *request.message_layer);
            backlog_message_layer=*request.message_layer; backlog_message_layer_configured=true;
        }
        backlog_icons.swap(icons);
        if (request.hide_layers) backlog_hide_layers = *request.hide_layers;
        const auto clear = request.store_configuration.parameters.find("clear");
        if (clear != request.store_configuration.parameters.end())
            (void)backlog.consume_clear(clear->second);
    }
    bool enter_backlog_menu() {
        if (backlog_previous_status || backlog_bound_root || backlog_restoring || debug_skip_target || avoid_active
            || hide_previous_status || scene_transition || script.dialog_active() || has_fullscreen_video())
            throw std::logic_error("backlog menu requires an ordinary resident view without another modal/attached owner");
        if (!script.started() || (script.status()!=0 && script.status()!=1 && script.status()!=3 && script.status()!=4))
            throw std::logic_error("backlog menu requires an owned ordinary script status");
        auto view=make_backlog_view(BacklogViewMode::pages);
        if (!view) return false;
        if (!backlog_text_activity || backlog_text_activity->view.lock() != view
            || !actual_backlog_receiver_current(*backlog_text_activity))
            throw std::logic_error("Backlog Enter lacks its actual prepared row activity");
        const auto previous = script.status();
        const auto clock = script_clock_recorded ? std::optional<std::uint32_t>(script_now) : std::nullopt;
        auto resident = RuntimeResidentAccess::make(ScriptResidentKind::backlog, previous, clock,
            input_controller.settings().use_touch_hold);
        backlog_menu_owner = backlog_text_activity->source_message;
        backlog_previous_status = script.enter_backlog(); backlog_view = std::move(view);
        backlog_text_activity->resident = std::move(resident);
        RuntimeResidentAccess::attach(script, backlog_text_activity->resident);
        click_waiting=false; sync_touch_hold_from_status();
        transition_backlog_presentation(false);
        consume_mode_transition(ModeEventKind::backlog,false,true);
        return true;
    }
    void leave_backlog_menu() {
        if (!backlog_previous_status || !backlog_view || !backlog_text_activity
            || script.status()!=6 || backlog_restoring)
            throw std::logic_error("backlog restore requires its actual active status-6 owner");
        const auto activity = backlog_text_activity;
        if (!actual_backlog_receiver_current(*activity) || activity->view.lock() != backlog_view
            || !activity->resident || RuntimeResidentAccess::live(script) != activity->resident)
            throw std::logic_error("Backlog Leave lacks the same real resident activity");
        struct Guard { bool& active; explicit Guard(bool& value):active(value){active=true;}
            ~Guard(){active=false;} } guard(backlog_restoring);
        const auto leaving = backlog_view;
        if (backlog_outgoing_text.size() >= maximum_text_manager_owners)
            throw std::length_error("Backlog retained OUT display leases exceed their bound");
        backlog_outgoing_text.reserve(backlog_outgoing_text.size() + 1);
        const auto finish_leave = [&] {
            // Out callbacks observe the restored Script but the real active View,
            // as before. G then clears up_out and releases only its display lease.
            leaving->leave();
            backlog_outgoing_text.push_back({activity->receiver, activity->message,
                activity->root, activity->text_template->current});
            if (backlog_view == leaving) {
                backlog_view.reset(); backlog_text_activity.reset(); backlog_menu_owner=0;
            }
        };
        script.restore_backlog(*backlog_previous_status); backlog_previous_status.reset(); sync_return_input();
        activity->resident.reset();
        try {
            transition_backlog_presentation(true);
            replay_deferred_layers();
            consume_mode_transition(ModeEventKind::backlog,true,false);
        } catch (...) {
            finish_leave(); throw;
        }
        finish_leave();
    }
    void consume_backlog_voice(const std::shared_ptr<BacklogView>& view, Affine2D transform={},
                               const InputSnapshot* prepared_input=nullptr) {
        const auto request=view->pick_voice(prepared_input ? *prepared_input : ui_input(),transform);
        if (!request || view!=backlog_view || !view->accepts(*request)) return;
        if (!request->owner || !request->link
            || request->owner->actual_timeline().message_owner(request->owner->actual_timeline().selected_message())!=request->message)
            throw std::logic_error("Backlog voice lacks its actual selected Text Link receiver");
        const auto owner = runtime_owner ? runtime_owner->impl_.get() : nullptr;
        const auto root = backlog_bound_root;
        const auto events=request->owner->consume_link_input(request->message,{{request->link,true,true}});
        if (std::none_of(events.begin(),events.end(),[&](const auto& event){
            return event.owner==request->message && event.link==request->link && event.type==TextLinkEventType::click;
        })) return;
        // Actual OnClick has already disabled every Link of this receiver.
        // A failed PlayVoice deliberately retains that completed prefix.
        play_backlog_voice(request->voice);
        if (!runtime_owner || runtime_owner->impl_.get() != owner || owner != this || retired
            || view != backlog_view || root != backlog_bound_root || !view->accepts(*request)
            || request->owner->actual_timeline().message_owner(request->owner->actual_timeline().selected_message())!=request->message) return;
        // Rev3294 PlayVoice tail-calls the same receiver's EnableLink only on success.
        request->owner->apply({"linkenable",{},request->voice.source,request->voice.line},{false,false});
    }
    void consume_backlog_stage(SceneNodeId id) {
        if (!layer_scene.contains(id) || !layer_call_alpha(layer_scene,layer_interactions,id,false)) return;
        const auto bound=backlog_roots.find(id);
        if (bound!=backlog_roots.end() && backlog_bound_root==id && bound->second==backlog_view)
            consume_backlog_voice(bound->second,backlog_transform(layer_scene,id));

    }
    void consume_backlog_overlay_stage() {
        if (!backlog_previous_status || !backlog_view) return;
        if (!backlog_text_activity || backlog_text_activity->view.lock() != backlog_view
            || !actual_backlog_receiver_current(*backlog_text_activity)) return;
        const auto value = backlog_text_activity->text_template->current.snapshot();
        const auto& properties = value.node.properties;
        if (!properties.visible || !properties.transform_active || properties.opacity <= 0 || properties.tint.a <= 0) return;
        const auto input = ui_input();
        if (properties.clip) {
            // G's hit consumer uses raw pixel centres independently of the
            // logical mouse coordinate; use the same frozen input here.
            const auto& clip = *properties.clip;
            const auto x = double(input.raw_mouse.x) + .5, y = double(input.raw_mouse.y) + .5;
            if (x < clip.x || y < clip.y || x >= double(clip.x) + clip.width
                || y >= double(clip.y) + clip.height) return;
        }
        const auto transform = compose_affine(properties.transform, {1,0,0,1,0,-backlog_view->top()});
        consume_backlog_voice(backlog_view, transform, &input);
    }
    bool consume_backlog_properties(const ScriptTag& tag) {
        const auto name=tag.parameters.find("id");
        if (name==tag.parameters.end()) return false;
        const auto target=layers.lookup(name->second);
        const auto bound=target ? backlog_roots.find(target->id) : backlog_roots.end();
        if (bound==backlog_roots.end() || !backlog_bound_root || *backlog_bound_root!=target->id) return false;
        const auto top=tag.parameters.find("top");
        if (top==tag.parameters.end()) return false;
        const auto requested=drag_area_number(top->second);
        auto other=tag; other.parameters.erase("top");
        edit_ordinary_layer(other); // The common Scene/property transaction owns the remaining fields.
        bound->second->set_top(requested); // Actual SetTop clamp drives both draw and voice placement.
        return true;
    }

    BacklogPage prepare_recorded_backlog_page(BacklogPage page, TextOwnerId owner) {
        const auto epoch = text_layers.actual_timeline().owner_page_generation(owner);
        const auto origin = history_font_origin_epochs.find(owner);
        if (!backlog.include_font() || (epoch && origin != history_font_origin_epochs.end()
                                      && origin->second == *epoch)) {
            auto recorded = prepare_backlog_recorded_page(page, page.start_fonts, backlog.include_font());
            return std::move(recorded.page);
        }
        // A first/legacy imported page has no proven RP start-page producer.
        // Its full Project baseline keeps that distinct origin, not a guessed
        // suffix of the current active font stack.
        return page;
    }
    void consume_rp(const ScriptTag& tag) {
        for (const auto& field : tag.parameters)
            if (field.first != "backlog" && !event_routing_field(tag, field.first))
                { if (!command_log_and_return) throw std::invalid_argument("unsupported rp font/layout or clear-animation field"); }
        // Rev3294 release writes status zero before synchronous wait-out and
        // only then detaches the icon. rp cannot synthesize that lifecycle.
        if (!active_glyph.empty() || homing_glyph || active_glyph_homing)
            throw std::logic_error("rp while a glyph is active is unsupported");
        const auto out = ordinary_skip_active(skip) || debug_skip_target
            ? std::vector<TextAlphaTween>{} : text_layers.tween_configuration(TextTweenConfiguration::out);
        const auto selected = std::string(text_layers.actual_timeline().selected_message());
        if (selected.size() > 256 || (!pending_history.count(selected) && pending_history.size() >= FontState::maximum_messages))
            throw std::length_error("pending history exceeds its message-key budget");
        // RP clears one recorded page. Allocate all new keys and rule
        // copies before Clear; keep unrelated BOWS and backlog entries in place.
        decltype(pending_history) new_page;
        if (!pending_history.count(selected)) new_page.try_emplace(selected);
        decltype(bows_page_prohibit) page_prohibit;
        decltype(bows_page_indent) page_indent;
        if (!replaying_bows_stage) {
            const auto prohibit=bows_current_prohibit.find(selected);
            if (prohibit!=bows_current_prohibit.end()) page_prohibit.insert(*prohibit);
            const auto indent=bows_current_indent.find(selected);
            if (indent!=bows_current_indent.end()) page_indent.insert(*indent);
        }
        const auto found = pending_history.find(selected);
        const auto mode = tag.parameters.find("backlog");
        const auto override_mode = mode == tag.parameters.end() ? std::nullopt
            : std::optional<std::string_view>(mode->second);
        const bool recording = backlog.records_page(override_mode);
        BacklogPage page;
        const auto owner=text_layers.actual_timeline().message_owner(selected);
        if (recording) {
            page.start_fonts = text_layers.page_start_fonts();
            if (text_layers.owner_has_logical_polygon_hierarchy(owner))
                page.logical_bounds = text_polygon_envelope(text_layers.owner_polygons(owner));
        }
        const auto consumed_bytes = found != pending_history.end() ? found->second.bytes : 0;
        if (recording && found != pending_history.end()) page.tags = found->second.capture();
        if (recording) {
            const auto annotation = variables.peek("s.backlog.annotation");
            if (annotation) page.annotation = script_value_text(*annotation);
            page = prepare_recorded_backlog_page(std::move(page), owner);
        }
        std::vector<TextOwnerId> expired_origins;
        for (const auto& old:history_font_origin_epochs)
            if (!text_layers.actual_timeline().contains_owner(old.first)) expired_origins.push_back(old.first);
        decltype(history_font_origin_epochs) new_origin;
        if (!history_font_origin_epochs.count(owner)) new_origin.try_emplace(owner,0);
        auto clear = text_layers.stage_clear_selected(out);
        if (!text_layers.can_commit_clear(clear))
            throw std::logic_error("rp text clear reservation was invalidated");
        // Append may allocate; every remaining publication is nonthrowing and
        // the text owner remains reserved until that publication completes.
        backlog.append_page(page, override_mode);
        if (!text_layers.commit_clear(std::move(clear))) std::terminate();
        const auto epoch = text_layers.actual_timeline().owner_page_generation(owner);
        if (!epoch) std::terminate();
        for (const auto id:expired_origins) history_font_origin_epochs.erase(id);
        history_font_origin_epochs.merge(new_origin);
        history_font_origin_epochs.at(owner)=*epoch;
        pending_history.merge(new_page);
        auto& next_page = pending_history.at(selected);
        next_page.tags.clear();
        next_page.bytes = 0;
        pending_history_bytes-=consumed_bytes;
        if (!page_prohibit.empty()) {
            publish_map_entries(bows_page_prohibit,page_prohibit);
            bows_current_prohibit.erase(selected);
        }
        if (!page_indent.empty()) {
            publish_map_entries(bows_page_indent,page_indent);
            bows_current_indent.erase(selected);
        }
    }
    void consume_stop(const ScriptTag& tag) {
        StopCommandConsumers consumers;
        consumers.controls = [this] { return StopControlState{skip, debug_skip_target, autosave, automode.stop_by_stop}; };
        consumers.status = [this] { return script.status(); };
        consumers.text_tweens = [this](StopTweenSource source) {
            if (text_tweens) return text_tweens(source == StopTweenSource::skip);
            return source == StopTweenSource::selected_message
                ? text_layers.tween_configuration(TextTweenConfiguration::in) : std::vector<TextAlphaTween>{};
        };
        consumers.assign_text = [this](const std::vector<TextAlphaTween>& specs) {
            return text_layers.assign_tweens(specs, true);
        };
        consumers.publish_status = [this](std::int32_t status) {
            if (status != 3) throw std::logic_error("Stop consumer received an invalid status");
            script.stop();
        };
        consumers.save = story_save;
        consumers.disable_automode = [this] {
            auto next = automode;
            const auto effects = set_automode_mode(next, false, false, automode_wait_context());
            publish_automode(std::move(next), effects);
        };
        consume_stop_command(tag, text_layers.actual_timeline(), input_controller, consumers);
    }
    void publish_native_click_wait(const ScriptTag& source) {
        script.set_status(1);
        input_controller.set_use_touch_hold(automode.allow);
        // Internal new1 notifies even when the previous status was already1.
        // Publish bookkeeping first so the next frame adds no duplicate edge.
        click_waiting = true;
        struct SyncClickOwner {
            ScriptScheduler& script;
            bool& click_waiting;
            ~SyncClickOwner() { click_waiting = script.status() == 1; }
        } sync_click{script, click_waiting};
        notify_handler(1);
        click_waiting = script.status() == 1;
        // Synchronous wait-in can change the actual mode/policy owners.
        if (!ordinary_skip_active(skip) && !debug_skip_target)
            dispatch_save_intent(resolve_save_intent(autosave, SaveTrigger::story_status, source), story_save);
    }
    void publish_wait_status(std::int32_t requested, const ScriptTag& source) {
        // The actual reason was staged before this common internal publication.
        // Repeated new1 must run its own native wait-in and live SaveIntent.
        if (requested == 1) publish_native_click_wait(source);
        else input_controller.set_use_touch_hold(false);
    }
    void consume_at_marker(const ScriptTag& tag) {
        require_input_owner();
        const auto status = script.status();
        if (!script.started() || loading_asb_program || editing_layer_state || scene_transition
            || has_fullscreen_video() || script.dialog_active() || hide_previous_status || avoid_active
            || (status != 0 && status != 1 && status != 3 && status != 4 && status != 15))
            throw std::logic_error("at-marker requires an owned ordinary script state");
        // Own provenance across wait-in callbacks and nested command frames.
        const auto source = tag;
        AtMarkerConsumers consumers;
        consumers.controls = [this] { return AtMarkerControls{skip, debug_skip_target}; };
        consumers.text_tweens = [this](AtMarkerTweenSource selected) {
            if (text_tweens) return text_tweens(selected == AtMarkerTweenSource::skip);
            return selected == AtMarkerTweenSource::selected_message
                ? text_layers.tween_configuration(TextTweenConfiguration::in) : std::vector<TextAlphaTween>{};
        };
        consumers.publish_native_status_one = [this](const ScriptTag& request) { publish_native_click_wait(request); };
        consume_at_marker_command(source, text_layers, consumers);
    }
    void consume_ordinary_wait(const ScriptTag& tag, std::uint32_t now) {
        for (const auto& field : tag.parameters)
            if (field.first != "scenario" && field.first != "input" && field.first != "time"
                && !event_routing_field(tag, field.first))
                { if (!command_log_and_return) throw std::invalid_argument("unsupported text wait field"); }
        script.validate_step_clock(now);
        const auto status = script.status();
        if (status != 0 && status != 1 && status != 3 && status != 4)
            throw std::logic_error("text wait requires a supported current script status");
        const auto source = tag;
        WaitReasons reasons;
        WaitCommandConsumers consumers;
        consumers.status = [this] { return script.status(); };
        consumers.text_tweens = [this](StopTweenSource source) {
            if (text_tweens) return text_tweens(source == StopTweenSource::skip);
            return source == StopTweenSource::selected_message
                ? text_layers.tween_configuration(TextTweenConfiguration::in) : std::vector<TextAlphaTween>{};
        };
        consumers.assign_text = [this](const std::vector<TextAlphaTween>& specs) {
            return text_layers.assign_tweens(specs, true);
        };
        const auto scenario = ScriptScheduler::wait_scenario(tag);
        const auto reason = scenario == 2 ? ScriptTextWait::clear : ScriptTextWait::display;
        const bool text_reason = scenario == 1 || scenario == 2;
        if (text_reason && script.text_wait() != ScriptTextWait::none && script.text_wait() != reason)
            throw std::logic_error("coexisting display and clear wait reasons are unsupported");
        consumers.publish_status = [this, reason, text_reason, now, &reasons, &source](std::int32_t requested) {
            if (text_reason) script.wait_text(reason, requested == 1 ? 1 : 0, now);
            else script.wait_timer(reasons.deadline, requested == 1 ? 1 : 0, now);
            publish_wait_status(requested, source);
        };
        const auto result = consume_wait_command(source, {now, skip, debug_skip_target}, reasons,
                                                 text_layers.actual_timeline(), consumers);
        if ((touch_release.consuming_wait || tap_handler()) && input_controller.plain_tap()
            && result.status_published && result.requested_status == 1 && result.branch == WaitBranch::time
            && source.parameters.count("time") && now != 0 && reasons.deadline == now)
            touch_release.deadline = now;
    }
    bool release_script_wait() {
        const auto previous = script.status();
        if (script.scene_transition_active() || (previous != 1 && previous != 3 && previous != 4)) return false;
        // Validate an actual release before status publication. An idle wait
        // neither restores its icon nor repeatedly copies the full holder.
        if (!active_glyph.empty()) (void)stage_glyph_off();
        // Native internal0 publishes status before wait-out, then clears the
        // live reason fields. The callback can read the old reasons and select
        // another status; cleanup must not overwrite that selection.
        script.set_status(0);
        input_controller.set_use_touch_hold(false);
        click_waiting = false;
        struct ClearReasons {
            ScriptScheduler& script;
            bool& click_waiting;
            ~ClearReasons() {
                script.clear_wait_reasons();
                click_waiting = script.status() == 1;
            }
        };
        std::exception_ptr callback_failure;
        {
            ClearReasons clear{script, click_waiting};
            try { if (previous == 1) notify_handler(2); }
            catch (...) { callback_failure = std::current_exception(); }
        }
        // Wait-out can edit both scene versions. Stage Off from their then-live
        // values, rather than publishing a pre-callback whole-scene copy.
        try {
            auto glyph = stage_glyph_off();
            precheck_glyph_visibility(glyph.get());
            commit_glyph_off(glyph.get());
        } catch (...) {
            if (callback_failure) std::rethrow_exception(callback_failure);
            throw;
        }
        if (callback_failure) std::rethrow_exception(callback_failure);
        return true;
    }
    bool poll_wait_reasons(std::uint32_t now) {
        WaitReasons reasons;
        reasons.deadline = script.deadline().value_or(0);
        reasons.time = script.time_wait();
        reasons.text_tween = script.text_wait() == ScriptTextWait::display;
        reasons.text_clear_tween = script.text_wait() == ScriptTextWait::clear;
        reasons.sound = script.sound_wait().has_value();
        if (reasons.sound) reasons.sound_target = {script.sound_wait()->name, script.sound_wait()->handle};
        reasons.video = script.video_wait().has_value();
        if (reasons.video) reasons.video_name = script.video_wait()->name;
        WaitReasonConsumers consumers;
        consumers.automode_timer_ready = [this] { return automode_sync_ready(automode, audio); };
        consumers.text_clear_tween_finished = [this] { return text_layers.actual_timeline().was_clear_tween_finished(); };
        consumers.sound_playing = [this](const WaitSoundTarget& sound) { return audio.info(sound.channel).playing; };
        consumers.video_playing = [this](std::string_view name) {
            if (!video) return false;
            // E-36: a wait resolves editable next by name on every poll. This
            // identity is separate from an instance-owned finish listener.
            const auto layer = layers.lookup(name);
            if (!layer) return false;
            const auto found = video_layers.find(layer->id);
            if (found == video_layers.end() || !video->contains(found->second)) return false;
            const auto state = video->info(found->second).state;
            return state == VideoState::playing || state == VideoState::paused;
        };
        bool released = false;
        consumers.release_status = [this, &released] { released = release_script_wait(); };
        consume_wait_reasons({script.status(), now, automode.active, debug_skip_target != 0},
                            reasons, text_layers.actual_timeline(), consumers);
        return released;
    }
    void wait_video(const ScriptTag& tag, std::uint32_t now) {
        script.validate_step_clock(now);
        const auto& name = tag.parameters.at("video");
        (void)LayerPath::parse(name);
        WaitReasons reasons;
        WaitCommandConsumers consumers;
        consumers.status = [this] { return script.status(); };
        consumers.publish_status = [this, &name, now](std::int32_t status) {
            script.wait_video(name, status == 1 ? 1 : 0, now);
        };
        consume_wait_command(tag, {now, skip, debug_skip_target}, reasons,
                             text_layers.actual_timeline(), consumers);
    }
    bool enter_registered_macro(const ScriptTag& tag) {
        if (macros.files().empty()) return false;
        if (loading_asb_program)
            throw std::logic_error("macro invocation during script loading is unsupported");
        const auto current_file = std::string(script.selected_id());
        const auto invocation = macros.resolve(tag,
            [this, &current_file](std::string_view file, std::string_view label) -> std::optional<std::string> {
                auto selected = file.empty() ? current_file : std::string(file);
                if (!ensure_script_program(selected) || !script.program_label(selected, label))
                    return std::nullopt;
                return selected;
            });
        if (!invocation) return false;
        if (macro_calls == UINT64_MAX) throw std::length_error("macro invocation counter exhausted");
        if (!enter_macro(*invocation, script, commands, variables, asb_identifier_policy)) return false;
        ++macro_calls;
        return true;
    }
    void process_current(std::optional<std::size_t> lua_tag_bytes = {}) {
        if (animation_append_admission && command_frames.back().name != "anime")
            animation_append_admission.reset();
        CommandPolicyScope command_scope(native_command_returns());
        try { process_current_impl(lua_tag_bytes); }
        catch (const std::length_error&) { throw; } // Allocation/admission failures are not script warnings.
        catch (const std::exception& error) {
            const auto& tag = command_frames.back();
            const std::string_view message(error.what());
            if (native_command_returns() && tag.name == "load" && std::exchange(bows_failure_restored, false)) {
                observe_runtime_diagnostic("bows_load_rolled_back", tag.source, message, tag);
                return;
            }
            const bool paired = (tag.name == "ruby" && message == "nested ruby collection is unsupported")
                || (tag.name == "/ruby" && message == "ruby close requires an open collection")
                || (tag.name == "/font" && message == "font close cannot remove the stack floor");
            const bool resource_command = tag.name == "video" || tag.name == "lyc" || tag.name == "slider" || tag.name == "anime";
            const bool missing_resource = resource_command && (message.find("not found") != message.npos
                || message.find("does not exist") != message.npos || message.find("not registered") != message.npos
                || message.find("unsupported image") != message.npos || message.find("unsupported video") != message.npos
                || message.find("invalid data") != message.npos);
            const bool slider_parameter = tag.name == "slider" && dynamic_cast<const std::invalid_argument*>(&error);
            const bool video_open = tag.name == "video" && (dynamic_cast<const std::invalid_argument*>(&error)
                || dynamic_cast<const std::runtime_error*>(&error));
            if (!native_command_returns() || !(paired || missing_resource || slider_parameter || video_open)) throw;
            observe_runtime_diagnostic("command_return", tag.source, message, tag);
        }
    }
    void process_current_impl(std::optional<std::size_t> lua_tag_bytes) {
        if (script.dialog_active() || script.fullscreen_video_active())
            throw std::logic_error("the owned modal view pauses command execution until completion");
        auto& tag = command_frames.back();
        if (sound_finish_command(tag.name)) {
            require_audio_owner();
            if (reading_script_resource || audio_loading || consuming_sound_completions)
                throw std::logic_error("sound finish registration during resource reading or completion dispatch is unsupported");
        }
        if (window_events.handles(tag.name)) {
            require_input_owner();
            if (reading_script_resource || audio_loading || editing_layer_state)
                throw std::logic_error("window registration during resource reading, audio loading or state publication is unsupported");
        }
        auto bytes = lua_tag_bytes ? *lua_tag_bytes : validate_tag(tag);
        if (tag.name.empty()) return;
        for (auto& field : tag.parameters) {
            const auto passes = dollar_passes(field.second);
            if (passes != 0) {
                auto expanded = field.second.substr(passes);
                const auto without = bytes - field.second.size();
                for (std::size_t pass = 0; pass < passes; ++pass) {
                    expanded = expression_text(expanded);
                    const bool is_var_pluto_data = tag.name == "var" && field.first == "data"
                        && is_native_pluto_blob(expanded);
                    const std::size_t max_tag_bytes = is_var_pluto_data
                        ? (64 * 1024 + maximum_pluto_variable_bytes) : (64 * 1024);
                    if (expanded.size() > max_tag_bytes - without)
                        throw std::length_error("expanded tag bytes exceed 64 KiB");
                }
                bytes = without + expanded.size();
                field.second = std::move(expanded);
            }
        }
        if (tag.line >= 0 && tag_filter != LUA_NOREF) {
            const int base = lua_gettop(lua);
            LuaCharsetScope charset_scope(*lua_context,lua_reference_charset(tag_filter));
            lua_rawgeti(lua, LUA_REGISTRYINDEX, tag_filter_trampoline);
            const int status = lua_pcall(lua, 0, 1, 0);
            if (status != 0) {
                const auto error = lua_type(lua, -1) == LUA_TSTRING
                    ? string_arg(lua, -1) : std::string_view("non-string tag filter error");
                record("tag_filter_error", tag.source, error, &tag);
                scratch = "[Lua] TagFilter " + tag.name + ": " + std::string(error);
            }
            const bool blocked = status == 0 && lua_tointeger(lua, -1) != 0;
            lua_settop(lua, base);
            if (status != 0) write_host_log(1, scratch);
            if (blocked) return;
        }
        if (observe_commands) {
            if (observed_commands == UINT64_MAX) throw std::length_error("command observation sequence exhausted");
            last_command_observation = observe_command(tag, ++observed_commands);
        }
        if (avoid_active && (tag.name == "video" || tag.name == "trans"
            || tag.name == "hide" || tag.name == "exec" || tag.name == "debugskip"))
            throw std::logic_error("view mutation during operational avoid is unsupported");
        if (!native_command_returns() && layer_tween_sequence && tag.name != "lytween" && tag.name != "/tweenset") {
            layer_tween_sequence.reset();
            throw std::logic_error("open tweenset accepts only segments and its closing tag");
        }
        if (tag.name == "avoid") {
            if (avoid_active)
                throw std::logic_error("active avoid reconfiguration is outside the supported scope");
            avoid.configure(tag); return;
        }
        if (conditional_command(tag.name)) {
            if (loading_asb_program)
                throw std::logic_error("synchronous script position change during program loading is unsupported");
            const auto size = script.program_size(script.selected_id());
            if (!size) throw std::logic_error("conditional command requires a selected registered program");
            const auto request = conditional_request(tag, *size);
            if (request.next_index) script.set_position(std::nullopt, request.next_index);
            return;
        }
        if (scene_transition && ((text_layers.handles(tag.name) && !transition_message_selection(tag.name))
            || tag.name == "rp"
            || tag.name == "anime" || tag.name == "video" || tag.name == "lyshader"
            || tag.name == "glyph" || tag.name == "slider" || tag.name == "lyc" || builtin_command_route(tag.name) == "lydel" || tag.name == "lyrename"
            || tag.name == "lytween" || tag.name == "lytweendel"
            || tag.name == "tweenset" || tag.name == "/tweenset" || tag.name == "flip"
            || tag.name == "skip" || tag.name == "automode"
            || (tag.name == "exec" && parse_exec_command(tag, {skip.command_skip}).action != ExecAction::command_skip)))
            throw std::logic_error("concurrent Scene command during a type-1 trans is unsupported");
        if (tag.name == "trans" && !native_commands.count(tag.name) && !lua_commands.count(tag.name)) {
            consume_scene_transition(tag); return;
        }
        if (tag.name == "video") { consume_video(tag); record_bows_stage_command(tag); return; }
        if (tag.name == "glyph" && !native_commands.count(tag.name) && !lua_commands.count(tag.name)) {
            consume_glyph(tag); return;
        }
        if (tag.name == "reset" && !native_commands.count(tag.name) && !lua_commands.count(tag.name)) {
            for (const auto& field : tag.parameters)
                if (!event_routing_field(tag, field.first))
                    throw std::invalid_argument("reset supports its ordinary no-argument route only");
            if (!runtime_owner || !variable_persistence)
                throw std::logic_error("reset requires the Runtime owner and an explicit global/system store");
            require_normal_initialization_boundary();
            variable_persistence->save(variables, read_tracking, true);
            // The native Reset does not gate final main cleanup on Boot success.
            (void)runtime_owner->initialize_runtime_owner(true);
            clear_startup_user_variables(runtime_owner->impl_->variables);
            return;
        }
        if (tag.name == "var") { assign_variable(tag); return; }
        if (tag.name == "save" && !native_commands.count(tag.name) && !lua_commands.count(tag.name)) {
            const auto file = tag.parameters.find("file");
            if (file != tag.parameters.end() && !file->second.empty()) {
                const auto result=save_slot_disk(file->second);
                if(result.disposition!=SlotPublishDisposition::committed)
                    throw std::runtime_error("story save was not committed: "+result.detail);
                return;
            }
            if (!variable_persistence)
                throw std::logic_error("global/system save requires an explicit owned store");
            variable_persistence->save(variables, read_tracking, true);
            return;
        }
        if(tag.name=="load" && !native_commands.count(tag.name) && !lua_commands.count(tag.name)) {
            const auto file=tag.parameters.find("file");
            if(file==tag.parameters.end() || file->second.empty())throw std::invalid_argument("load requires a named story slot");
            for (const auto& field : tag.parameters) {
                const auto& name = field.first;
                if (name != "file" && name != "type" && name != "time" && name != "input"
                    && name != "rule" && name != "vague" && !event_routing_field(tag, name))
                    throw std::invalid_argument("unsupported story load field: " + name);
            }
            load_slot_disk(file->second, &tag);
            return;
        }
        if(tag.name=="takess" && !native_commands.count(tag.name) && !lua_commands.count(tag.name)) {
            take_screenshot();return;
        }
        if(tag.name=="savess" && !native_commands.count(tag.name) && !lua_commands.count(tag.name)) {
            save_slot_screenshot(tag);return;
        }
        if (tag.name == "voice" || tag.name == "/voice") { consume_voice(tag); return; }
        if (tag.name == "writebacklog") { backlog.apply_writebacklog(tag); return; }
        if (tag.name == "backlog") { consume_backlog_configuration(tag); return; }
        if (tag.name == "backloglayer") { consume_backlog_layer(tag); return; }
        if (tag.name == "rp") { consume_rp(tag); return; }
        if (tag.name == "hide" || tag.name == "rclick") {
            for (const auto& field : tag.parameters)
                if (field.first != "allow" && !(event_routing_field(tag, field.first) && field.first != "file"))
                    { if (!command_log_and_return) throw std::invalid_argument("unsupported native menu target or window field"); }
            const auto allow = tag.parameters.find("allow");
            const bool permitted = allow == tag.parameters.end() || backlog_field_enabled(allow->second);
            (tag.name == "hide" ? hide_allowed : rclick_allowed) = permitted;
            return;
        }
        if (tag.name == "mouse"
            && reference_commands.profile == ReferenceCommandProfile::android_arm64_rev3294) {
            consume_mouse_command(tag, mouse_command, MouseCommandProfile::android_arm64_rev3294);
            const auto left = tag.parameters.find("left");
            const auto top = tag.parameters.find("top");
            if (rebuild_options.allow_script_pointer_warp && left != tag.parameters.end() && top != tag.parameters.end()) {
                const auto x = lifecycle_int32_prefix(left->second);
                const auto y = lifecycle_int32_prefix(top->second);
                const auto settings = input_controller.transform_settings();
                const auto ratio = settings.ratio > 0.0f && std::isfinite(settings.ratio) ? settings.ratio : 1.0f;
                const auto rx = std::clamp(std::round(static_cast<double>(x) / ratio + settings.anchor.x),
                    static_cast<double>(std::numeric_limits<std::int32_t>::min()),
                    static_cast<double>(std::numeric_limits<std::int32_t>::max()));
                const auto ry = std::clamp(std::round(static_cast<double>(y) / ratio + settings.anchor.y),
                    static_cast<double>(std::numeric_limits<std::int32_t>::min()),
                    static_cast<double>(std::numeric_limits<std::int32_t>::max()));
                input_controller.report_mouse_position(RawLayerPoint{static_cast<std::int32_t>(rx), static_cast<std::int32_t>(ry)});
                if (slot_input_baseline_active) {
                    slot_input_baseline.mouse = input_controller.input().mouse;
                    slot_input_baseline.raw_mouse = input_controller.input().raw_mouse;
                }
            }
            return;
        }
        if (tag.name == "slider" && !native_commands.count(tag.name) && !lua_commands.count(tag.name)) {
            consume_slider(tag); return;
        }
        if (tag.name == "lyc" && !native_commands.count(tag.name) && !lua_commands.count(tag.name)) {
            edit_ordinary_layer(tag);
            record_bows_stage_command(tag);
            return;
        }
        if (tag.name == "lyedit" && !native_commands.count(tag.name) && !lua_commands.count(tag.name)) {
            const auto result=consume_layer_pixel_edit(tag);
            if(!result.ok()) {
                // Native CommandLyedit logs its owned nonempty String at level1
                // and returns. Finish/receiver guards have ended before a log
                // filter can enter Lua. Fixed literal charset is not tag charset.
                const auto message=engine_to_utf8(EngineCharset::cp932,result.native_error_bytes,{1024,1024});
                record("layer_pixel_edit_error",tag.source,message,&tag);
                write_host_log(1,message);
            }
            return;
        }
        if (tag.name == "anime" && !native_commands.count(tag.name) && !lua_commands.count(tag.name)) {
            if (!consume_anime(tag)) {
                observe_runtime_diagnostic("command_return", tag.source,
                    "anime target is missing or has no animation", tag);
                return;
            }
            record_bows_stage_command(tag);
            return;
        }
        if (tag.name == "lyshader" && !native_commands.count(tag.name) && !lua_commands.count(tag.name)) {
            require_input_owner();
            if (loading_asb_program || editing_layer_state)
                throw std::logic_error("layer shader registration during preparation/loading is unsupported");
            if (native_command_returns()) {
                layer_shaders.apply(tag, [&](std::string_view message) {
                    observe_runtime_diagnostic("shader_registration_failed", tag.source, message, tag);
                });
            } else layer_shaders.apply(tag);
            return;
        }
        if (builtin_command_route(tag.name) == "lydel" && !native_commands.count(tag.name) && !lua_commands.count(tag.name)) {
            edit_ordinary_layer(tag);
            record_bows_stage_command(tag);
            return;
        }
        if (tag.name == "lyrename" && !native_commands.count(tag.name) && !lua_commands.count(tag.name)) {
            rename_ordinary_layer(tag);
            return;
        }
        if (tag.name == "lyevent" && !native_commands.count(tag.name) && !lua_commands.count(tag.name)) {
            edit_ordinary_layer(tag);
            record_bows_stage_command(tag);
            return;
        }
        if (tag.name == "lyprop" && !native_commands.count(tag.name) && !lua_commands.count(tag.name)) {
            if (!consume_backlog_properties(tag)) {
                edit_ordinary_layer(tag);
                const auto id = tag.parameters.find("id");
                if (id != tag.parameters.end() && layers.lookup(id->second))
                    record_bows_stage_command(tag);
            }
            return;
        }
        if (tag.name == "lytween" && !native_commands.count(tag.name) && !lua_commands.count(tag.name)) {
            try { schedule_layer_tween(tag); }
            catch (...) { layer_tween_sequence.reset(); throw; }
            return;
        }
        if ((tag.name == "tweenset" || tag.name == "/tweenset")
            && !native_commands.count(tag.name) && !lua_commands.count(tag.name)) {
            try { consume_tween_sequence(tag); }
            catch (...) { layer_tween_sequence.reset(); throw; }
            return;
        }
        if (tag.name == "lytweendel" && !native_commands.count(tag.name) && !lua_commands.count(tag.name)) {
            finish_layer_tweens(tag);
            record_bows_stage_command(tag);
            return;
        }
        if (tag.name == "flip" && buffered_layers()
            && !native_commands.count(tag.name) && !lua_commands.count(tag.name)) {
            publish_ordinary_layers(); return;
        }
        if (text_layers.handles(tag.name) && !native_commands.count(tag.name) && !lua_commands.count(tag.name)) {
            if (hide_uses_alpha && (project_message_hidden || hide_previous_status)
                && (tag.name == "chgmsg" || tag.name == "/chgmsg"))
                throw std::logic_error("message selection during an owned alpha hide view is unsupported");
            consume_text_command(tag); return;
        }
        if (tag.name == "stop") { consume_stop(tag); return; }
        if (tag.name == "dialog") {
            if (dialog_modal) {
                if (reference_commands.profile == ReferenceCommandProfile::android_arm64_rev3294
                    && debug_skip_target) return;
                require_input_owner();
                const auto status = script.status();
                if (!script.started() || loading_asb_program || scene_transition
                    || hide_previous_status || project_message_hidden
                    || (status != 0 && status != 1 && status != 3 && status != 4)
                    || script.dialog_active())
                    throw std::logic_error("modal dialog requires an ordinary owned script state");
                modal_dialog.submit(tag, dialog_modal);
                script.enter_dialog();
                return;
            }
            if (!dialog_notification && reference_commands.profile != ReferenceCommandProfile::android_arm64_rev3294)
                throw std::logic_error("dialog requires an explicit reference profile or actual notification provider");
            const auto profile = dialog_notification ? DialogCommandProfile::embedding_notification
                                                    : DialogCommandProfile::android_arm64_rev3294;
            consume_dialog_command(tag, {profile, debug_skip_target}, dialog_notification); return;
        }
        if (mode_events.handles(tag.name)) { mode_events.apply(tag, script.selected_id()); return; }
        if (window_events.handles(tag.name)) {
            window_events.apply(tag, script.selected_id()); return;
        }
        if (tag.name == "keyconfig") {
            if (key_configuration.configure(tag) == KeyConfigResult::missing_role)
                write_host_log(1, "keyconfig requires role");
            return;
        }
        if (tag.name == "debug") {
            debug_command = parse_debug_command_fields(debug_command, tag.parameters);
            log_options.enabled = debug_command.mode != 0;
            log_options.maximum_level = debug_command.level;
            return;
        }
        if (tag.name == "file") {
            const auto result = consume_file_command(tag, *resources,
                [this](std::string_view path) { return magic_paths.resolve(path); });
            if (!result.completed) write_host_log(1, "file operation source or target was not found");
            return;
        }
        if (tag.name == "debugprint") {
            for (const auto& field : tag.parameters)
                if (field.first != "data" && field.first != "level" && !event_routing_field(tag, field.first))
                    { if (!command_log_and_return) throw std::invalid_argument("unsupported debugprint field: " + field.first); }
            const auto level = tag.parameters.find("level"), data = tag.parameters.find("data");
            const auto raw_level = level == tag.parameters.end() ? 0 : sound_integer(c_string_prefix(level->second));
            // The host logging service owns gating, filtering and final newline.
            // This project subset bounds levels to the existing Log domain.
            write_host_log(raw_level, std::string(c_string_prefix(script.selected_id())) + "("
                + std::to_string(tag.line) + "): "
                + (data == tag.parameters.end() ? std::string{} : log_c_string(data->second)));
            return;
        }
        if (tag.name == "calllua") { call_lua_command(); return; }
        if (builtin_command_route(tag.name) == "splay" || tag.name == "sxfade" || builtin_command_route(tag.name) == "seplay") { play_sound(tag); return; }
        if (sound_finish_command(tag.name)) { register_sound_finish(tag); return; }
        if (video_finish_command(tag.name)) { register_video_finish(tag); return; }
        if (tag.name == "setonpush") { key_events.setonpush(tag); return; }
        if (tag.name == "delonpush") { key_events.delonpush(tag.parameters); return; }
        if (tag.name == "macroadd") { macros.add(tag); return; }
        if (tag.name == "macrodel") { macros.remove(tag); return; }
        if (builtin_command_route(tag.name) == "sestop" || tag.name == "sefade" || tag.name == "sepan") {
            control_se(tag); return;
        }
        if (builtin_command_route(tag.name) == "sstop" || tag.name == "sfade" || tag.name == "span") {
            control_default_sound(tag); return;
        }
        if (tag.name == "lua") {
            if (!tag.loader_lua_complete)
                throw std::runtime_error("lua command requires the ASB load-time execution phase");
            return;
        }
        if (tag.name == "jump" || tag.name == "call") {
            if (loading_asb_program)
                throw std::logic_error("synchronous script transfer during ASB loading is unsupported");
            const auto file = tag.parameters.find("file"), label = tag.parameters.find("label");
            auto target_file = file == tag.parameters.end() || file->second.empty()
                ? std::string(script.selected_id()) : file->second;
            const auto target_label = label == tag.parameters.end() ? std::string_view{} : std::string_view(label->second);
            const bool loaded = ensure_script_program(target_file);
            const bool selected = loaded && (tag.name == "jump"
                ? ((!lua_call_frames.empty() || !callback_frames.empty())
                    ? script.event_jump(target_file, target_label, commands)
                    : script.jump(target_file, target_label, commands))
                : script.call(target_file, target_label, commands, variables));
            if (selected) finish_script_transfer();
            if (!selected) {
                scratch = "registered jump/call target was not found";
                record("script_target_not_found", tag.source, scratch);
                scratch = tag.source + "(" + std::to_string(tag.line) + "): " + "registered jump/call target was not found";
                write_host_log(1, scratch);
            }
            return;
        }
        if (tag.name == "exit") {
            if (loading_asb_program)
                throw std::logic_error("synchronous script transfer during ASB loading is unsupported");
            script.set_status(15);
            sync_return_input();
            if (variable_persistence)
                variable_persistence->save(variables, read_tracking, true);
            exit_requested = true;
            return;
        }
        if (tag.name == "return") {
            if (loading_asb_program)
                throw std::logic_error("synchronous script transfer during ASB loading is unsupported");
            script.return_from_call(commands, variables);
            sync_return_input();
            if (script.status() == 15 && variable_persistence)
                variable_persistence->save(variables, read_tracking, true);
            return;
        }
        if (tag.name == "skip") {
            const auto request = parse_skip_command(tag);
            if (!request.allow) {
                if (skip.command_skip) {
                    auto next = skip;
                    const auto effects = set_command_skip_mode(next, false, false);
                    publish_command_skip(next, effects);
                }
                // Command-out may change live control state. Permission and
                // unread remain visible at their old values to both callbacks.
                if (skip.control_skip) publish_control_skip(false);
            }
            skip.allow = request.allow;
            if (request.unread) skip.unread = *request.unread;
            return;
        }
        if (tag.name == "autosave") {
            autosave.apply(tag);
            return;
        }
        if (tag.name == "alreadyread") {
            const auto request = parse_alreadyread_command(tag);
            read_tracking.apply(request);
            if (request.clear && variable_persistence) variable_persistence->clear_read_history();
            return;
        }
        if (tag.name == "exec") {
            require_input_owner();
            const auto request = parse_exec_command(tag, {skip.command_skip});
            dispatch_exec_command(request, [this](const ExecCommandRequest& action) {
                if (action.action == ExecAction::automode) {
                    auto next = automode;
                    const auto effects = set_automode_mode(next, action.enabled, action.force, automode_wait_context());
                    publish_automode(std::move(next), effects);
                } else if (action.action == ExecAction::command_skip) {
                    auto next = skip;
                    const auto effects = set_command_skip_mode(next, action.enabled, action.force);
                    publish_command_skip(next, effects);
                } else if (action.action == ExecAction::backlog || action.action == ExecAction::hide) {
                    stage_exec_menu(action);
                } else {
                    throw std::runtime_error("exec rclick/hide requires unsupported native menu consumers");
                }
            });
            return;
        }
        if (tag.name == "automode") {
            require_input_owner();
            auto next = automode;
            const auto effects = execute_automode_command(next, tag, automode_wait_context());
            publish_automode(std::move(next), effects);
            return;
        }
        if (tag.name == "@") { consume_at_marker(tag); return; }
        if (tag.name == "wait") {
            if (ScriptScheduler::wait_input(tag) == 2 && should_bypass_input_two_wait(skip, debug_skip_target))
                return;
            const auto now = (script_stepping || (script_clock_recorded && host->milliseconds() < script_now))
                ? static_cast<std::uint64_t>(script_now) : host->milliseconds();
            if (now > UINT32_MAX) throw std::out_of_range("timed script wait requires a nonwrapping uint32 clock");
            if (tag.parameters.count("se")) wait_se(tag, static_cast<std::uint32_t>(now));
            else if (tag.parameters.count("video")) wait_video(tag, static_cast<std::uint32_t>(now));
            else consume_ordinary_wait(tag, static_cast<std::uint32_t>(now));
            change_wait(script.status() == 1);
            return;
        }
        if (tag.name == "caption"
            && reference_commands.profile == ReferenceCommandProfile::android_arm64_rev3294) {
            if (reference_commands.caption_no_effect_dispatches == UINT64_MAX)
                throw std::length_error("reference caption observation counter exhausted");
            ++reference_commands.caption_no_effect_dispatches;
            return;
        }
        const auto native = native_commands.find(tag.name);
        if (native != native_commands.end()) { native->second(tag); return; }
        const auto handler = lua_commands.find(tag.name);
        if (handler == lua_commands.end()) {
            if (enter_registered_macro(tag)) return;
            if (native_command_returns() && tag.name != "iem") {
                observe_runtime_diagnostic("unknown_command", tag.source, "unknown tag or undefined macro: " + tag.name, tag);
                return;
            }
            throw std::runtime_error("unsupported tag command: " + tag.name);
        }
        const int base = lua_gettop(lua);
        LuaCharsetScope charset_scope(*lua_context,lua_reference_charset(handler->second));
        lua_rawgeti(lua, LUA_REGISTRYINDEX, handler->second);
        lua_rawgeti(lua, LUA_REGISTRYINDEX, engine_reference);
        push_parameters(lua);
        const int status = lua_pcall(lua, 2, 0, 0);
        if (status != 0) {
            scratch.assign(lua_type(lua, -1) == LUA_TSTRING ? string_arg(lua, -1) : "non-string command error");
            lua_settop(lua, base); throw std::runtime_error(scratch);
        }
        lua_settop(lua, base);
    }
    struct LayerPropertySelection {
        const Scene* scene;
        SceneNodeId id;
        bool current;
    };
    std::optional<LayerPropertySelection> select_layer_property(std::string_view name,bool pending) const {
        const auto& tree=pending || !buffered_layers() ? layers : current_layers;
        const auto target=tree.lookup(name);
        if (!target) return {};
        const bool current=!pending || !buffered_layers()
            || (!forked_layer_states.count(target->id) && layer_scene.contains(target->id));
        const auto& scene=current ? layer_scene : pending_layer_scene;
        if (!scene.contains(target->id)) return {};
        return LayerPropertySelection{&scene,target->id,current};
    }
    std::optional<LayerInfoFields> query_layer_info(std::string_view name) const {
        (void)LayerPath::parse(name);
        const auto layer = layers.lookup(name);
        if (!layer) return std::nullopt;
        if (message_roots.count(layer->id))
            throw std::logic_error("get_layer_info message root properties are outside the supported scope");
        const bool current = !buffered_layers()
            || (!forked_layer_states.count(layer->id) && layer_scene.contains(layer->id));
        const auto& scene = current ? layer_scene : pending_layer_scene;
        const auto& states = current ? layer_interactions : pending_layer_interactions;
        const auto& events = current ? native_layer_events : pending_layer_events;
        const auto& node = scene.node(layer->id);
        const auto& interaction = states.at(layer->id);
        if (sliders.count(layer->id) || backlog_roots.count(layer->id))
            throw std::logic_error("UI get_layer_info field set is outside the supported scope");
        if (node.properties.clip || node.intermediate.mask)
            throw std::logic_error("get_layer_info frame clip or intermediate mask is outside the supported scope");
        const auto transform = compose_layer_transform(interaction.transform);
        const auto actual = node.properties.transform;
        if (actual.a != transform.a || actual.b != transform.b || actual.c != transform.c
            || actual.d != transform.d || actual.tx != transform.tx || actual.ty != transform.ty)
            throw std::logic_error("get_layer_info requires command-owned transform metadata");
        const auto state = events.state(layer->id);
        if (!state) throw std::logic_error("get_layer_info requires command-owned interaction metadata");
        const auto integer = [](float value) {
            if (!std::isfinite(value) || double(value) < INT32_MIN || double(value) >= 2147483648.0)
                throw std::out_of_range("layer information exceeds the bounded Integer domain");
            return static_cast<std::int32_t>(value);
        };
        const auto rectangle_text = [](const std::array<float, 4>& components) {
            std::string text;
            for (const auto value : components) {
                if (!std::isfinite(value) || std::abs(value) > 1e6)
                    throw std::out_of_range("layer information requires a bounded finite rectangle");
                std::array<char, 64> formatted{};
                const auto result = std::to_chars(formatted.data(), formatted.data() + formatted.size(),
                                                   value, std::chars_format::general, 9);
                if (result.ec != std::errc{})
                    throw std::runtime_error("layer information float formatting failed");
                if (!text.empty()) text += ',';
                text.append(formatted.data(), result.ptr);
            }
            return text;
        };
        const auto rect = node.logical_clip_rectangle();
        const std::array<float, 4> clip = rect ? std::array<float, 4>{float(rect->x), float(rect->y), float(rect->width), float(rect->height)}
                                             : std::array<float, 4>{};
        const auto logical = node.logical_bounds();
        float width = static_cast<float>(logical.width), height = static_cast<float>(logical.height);
        if (has_bound_animation(layer->id)) {
            const auto dimensions = bound_animation_key0_dimensions(*selected_animation_state(layer->id,!current)->read());
            width = static_cast<float>(dimensions.x); height = static_cast<float>(dimensions.y);
        }
        if (video_layers.count(layer->id)) {
            const auto dimensions = video_logical_dimensions(node, interaction);
            width = static_cast<float>(dimensions.x); height = static_cast<float>(dimensions.y);
        }
        const auto& position = interaction.transform.position;
        const auto& anchor = interaction.transform.anchor;
        const auto& scale = interaction.transform.scale;
        LayerInfoFields fields{
            {"left", integer(static_cast<float>(position.x))},
            {"top", integer(static_cast<float>(position.y))},
            {"width", integer(width)},
            {"height", integer(height)},
            {"anchorx", integer(static_cast<float>(anchor.x))},
            {"anchory", integer(static_cast<float>(anchor.y))},
            {"xscale", integer(static_cast<float>(scale.x) * 100.0f)},
            {"yscale", integer(static_cast<float>(scale.y) * 100.0f)},
            {"rotate", integer(interaction.transform.rotation_degrees)},
            {"alpha", integer(static_cast<float>(node.properties.opacity) * 255.0f)},
            {"reversex", std::int32_t(interaction.transform.reverse_x)}, {"reversey", std::int32_t(interaction.transform.reverse_y)},
            {"visible", std::int32_t(node.properties.visible)},
            {"clip", rectangle_text(clip)}, {"layermode", static_cast<std::int32_t>(node.style.mode)},
            {"negative", std::int32_t(node.style.negative)}, {"grayscale", std::int32_t(node.style.grayscale)},
            {"colormultiply", interaction.color_multiply}, {"shader", interaction.shader.read().shader},
            {"shaderconstant.size", static_cast<std::int32_t>(interaction.shader.read().constants.size())},
            {"clickablethreshold", static_cast<std::int32_t>(interaction.threshold)},
            {"draggable", std::int32_t(state->draggable)}, {"dragarea", rectangle_text(interaction.drag_area)}};
        if (node.image) {
            fields.emplace("surfacewidth", integer(static_cast<float>(node.image->width)));
            fields.emplace("surfaceheight", integer(static_cast<float>(node.image->height)));
        } else if (interaction.filled_alpha || video_layers.count(layer->id)) {
            fields.emplace("surfacewidth", integer(static_cast<float>(interaction.surface_width)));
            fields.emplace("surfaceheight", integer(static_cast<float>(interaction.surface_height)));
        }
        return fields;
    }
    void assign_variable(const ScriptTag& tag) {
        if (!fullscreen && reference_commands.profile == ReferenceCommandProfile::android_arm64_rev3294) {
            const auto system = tag.parameters.find("system");
            // Rev3294 has no fullscreen selector. An ordinary data assignment still takes priority.
            if (system != tag.parameters.end() && system->second == "fullscreen"
                && !tag.parameters.count("data"))
                return;
        }
        execute_variable_command(variables, tag,
            [this, &tag](std::string_view path) {
                return contains_resource(script_path_utf8(path, tag.string_charset));
            },
            [this](std::string_view id) -> std::optional<SoundInfo> {
                require_audio_owner(); validate_sound_id(id, false);
                const auto handle = audio.handle(id);
                return handle ? std::optional<SoundInfo>(audio.info(*handle)) : std::nullopt;
            }, platform_string, screen_dimensions, fullscreen, executable_parameters,
            rebuild_options.enable_psb_emote, [this] { return backlog.size(); },
            [this] {
                require_audio_owner();
                return audio.info(audio.default_handle().value_or(0));
            }, [this](std::string_view id) { return query_layer_info(id); },
            [this](std::size_t index) -> std::optional<CapturedHistory> {
                const auto page = backlog.tags(index);
                return page ? std::optional<CapturedHistory>(*page) : std::nullopt;
            }, [this](std::string_view id) -> std::optional<CapturedHistory> {
                const auto found = pending_history.find(id);
                return found == pending_history.end() ? std::nullopt : std::optional<CapturedHistory>(found->second.capture());
            }, save_resource_exists, [this] { return text_layers.selected_logical_metrics(); },
            [this](std::size_t index) -> std::optional<FontStack> {
                const auto page = backlog.page(index);
                return page ? std::optional<FontStack>(page->native_fonts ? *page->native_fonts : page->start_fonts) : std::nullopt;
            }, [this](std::string_view id) -> std::optional<FontStack> {
                if (!pending_history.count(id)) return std::nullopt;
                return text_layers.page_start_fonts(id);
            }, tag.string_charset, [this, &tag](std::string_view path) -> std::optional<FileTimestamp> {
                const auto key = magic_paths.resolve(script_path_utf8(path, tag.string_charset));
                if (!key) return {};
                const auto seconds = resources->save_modified_time_unix_seconds(*key);
                return seconds ? std::optional<FileTimestamp>(file_timestamp_local(*seconds)) : std::nullopt;
            }, unix_time);
    }
    static int direct_tag(lua_State* state) {
        auto& self = engine(state);
        const auto bytes = self.parse_tag(state, 2, self.native_command_returns());
        if (bytes) self.process_current(bytes);
        return 0;
    }
    static int queued_tag(lua_State* state) {
        auto& self = engine(state);
        self.parse_tag(state, 2);
        const auto& tag = self.command_frames.back();
        const bool from_tap = tag.name == "wait" && self.tap_handler();
        self.commands.push(tag);
        if (from_tap && !self.touch_release.queued_wait)
            self.touch_release.queued_wait = self.commands.size() - 1;
        return 0;
    }
    static int pump_operation(lua_State* state) {
        auto& self = context(state);
        if (self.pumping) throw std::logic_error("command queue pump is not reentrant");
        if (self.script.started() && self.script.status() != 15)
            throw std::logic_error("active script owns command consumption; use step_script");
        self.pumping = true; self.pumped = 0;
        while (self.pumped < self.pump_budget && self.commands.size()) {
            self.command_frames.push_back(self.commands.pop());
            self.process_current(); self.command_frames.pop_back(); ++self.pumped;
            if (self.retired) break;
        }
        self.pumping = false; lua_pushinteger(state, static_cast<lua_Integer>(self.pumped)); return 1;
    }
    enum class ScriptConsumption { idle, command_pause, budget };
    ScriptConsumption consume_running_script() {
        while (script.status() == 0 && script_consumed < pump_budget) {
            touch_release.consuming_wait = false;
            if (commands.size()) {
                command_frames.push_back(commands.pop());
                if (auto& offset = touch_release.queued_wait) {
                    if (*offset) --*offset;
                    else { offset.reset(); touch_release.consuming_wait = true; }
                }
            }
            else {
                const auto depth = script.call_depth();
                script_block = script.next_block(commands, variables);
                if (script.call_depth() != depth) sync_return_input();
                if (!script_block) {
                    if (script.status() == 15 && variable_persistence)
                        variable_persistence->save(variables, read_tracking, true);
                    if (script.status() == 0 && commands.size()) continue;
                    break;
                }
                command_frames.push_back(std::move(*script_block));
                script_block.reset();
                observe_program_read();
            }
            ++script_consumed;
            process_current(); command_frames.pop_back();
            if (retired) return ScriptConsumption::command_pause;
            if (consume_debug_skip()) return ScriptConsumption::command_pause;
            // A command-created/restored wait stops ordinary Execute. Natural
            // EOF restored above does not set this pause marker.
            if (script.status() != 0 && !debug_skip_target)
                return ScriptConsumption::command_pause;
        }
        return script.status() == 0 && script_consumed == pump_budget
            ? ScriptConsumption::budget : ScriptConsumption::idle;
    }
    void poll_script_waits(bool decision) {
        const auto previous_status = script.status();
        require_audio_owner();
        bool released = false;
        if (previous_status == 1 && (decision || ordinary_skip_active(skip) || debug_skip_target != 0)) {
            const bool finished_before_input = text_layers.was_tween_finished();
            const bool flagged = script.has_wait_reasons();
            if (finished_before_input) {
                if (flagged) variables.set("s.clickskip", std::int32_t{1});
                released = release_script_wait();
            } else {
                text_layers.finish_tweens();
                variables.set("s.clickskip", std::int32_t{1});
            }
        }
        if (!released && script.status() == 1 && automode.active
            && !script.has_wait_reasons() && script.deadline().value_or(0) == 0
            && text_layers.was_tween_finished()) {
            // Execute arms after actual text completion and GlyphOn, not at
            // @/SetStatus1 or SetAutoMode. Later frames do not restart it.
            show_ready_glyph();
            const auto value = variables.resolve("s.automodewait");
            const auto* integer = std::get_if<std::int32_t>(&value);
            const auto duration = integer ? *integer
                : detail::variant_string_integer(std::get<std::string>(value));
            script.arm_automode_wait(script_now, duration);
        }
        if (!released) released = poll_wait_reasons(script_now);
        if (!released) show_ready_glyph();
        change_wait(script.status() == 1);
    }
    static int script_operation(lua_State* state) {
        auto& self = context(state);
        try { return self.consume_script_frame(); }
        catch (...) { self.rollback_bows_transition(); throw; }
    }
    int consume_script_frame() {
        animation_append_admission.reset();
        auto& self = *this;
        if (self.pumping || self.script_stepping) throw std::logic_error("script step is not reentrant");
        self.script_stepping = true; self.pumping = true; self.script_consumed = 0;
        self.script.record_frame_clock(self.script_now);
        self.script_clock_recorded = true;
        if (self.script.dialog_active() && !self.script_frame) {
            self.script_stepping = false; self.pumping = false;
            return 0;
        }
        if (self.bows_transition_completed) self.accept_bows_transition();
        // Empty-line Block work still owns a manager phase after its glyphs retire.
        self.advance_text_manager_cohort(self.script_now);
        self.advance_layer_tweens(self.script_now);
        self.advance_anime(self.script_now);
        self.advance_video(self.script_now);
        if (self.video) self.video->prepare_audio_output();
        if (self.script_frame) {
            self.advance_sound_fades(self.script_now);
            self.apply_audio_system_variables();
        }
        self.advance_scene_transition(self.script_now, SceneTransitionAdvance::clock);
        if (self.bows_transition_completed) {
            self.script_stepping = false; self.pumping = false;
            return 0;
        }
        if (self.script_frame) {
            // Native status9 gates input, rather than freezing Stage/media.
            // The embedding still supplies device/touch samples and PCM.
            if (!self.script.dialog_active()) self.prepare_key_input_phase();
            self.consume_layer_stage();
            auto remaining = self.script_frame_pcm_frames;
            while (remaining) {
                const auto limit = self.video ? std::min(self.audio_limits.maximum_mix_frames,
                    self.video_service_limits.max_mix_frames) : self.audio_limits.maximum_mix_frames;
                const auto count = std::min(remaining, limit);
                (void)self.mix_media(count);
                remaining -= count;
            }
        }
        self.pump_sound_completions();
        if (self.script_frame) self.notify_handler(0);
        if (self.script.dialog_active()) {
            self.key_input_phase_ready = false;
            self.script_stepping = false; self.pumping = false;
            return 0;
        }
        if (self.consume_debug_skip()) {
            self.key_input_phase_ready = false;
            self.script_stepping = false; self.pumping = false; return 0;
        }
        self.prepare_key_input_phase();
        self.key_input_phase_ready = false;
        // The configured Auto-stop action precedes ordinary wait/menu input.
        // Its click ends this Execute pass, even if the out callback changes
        // the caret or queues a handler. It cannot also reveal/advance text.
        if (self.consume_automode_exit_input()) {
            // Record a shared Ctrl/Auto-stop key for the next decision phase.
            if (self.script_frame && self.scene_transition) self.consume_control_input();
            self.script_stepping = false; self.pumping = false; return 0;
        }
        if (self.script_frame && self.consume_command_skip_exit_input()) {
            self.script_stepping = false; self.pumping = false; return 0;
        }
        if (self.poll_exec_menu_timer()) {
            self.script_stepping = false; self.pumping = false; return 0;
        }
        if (self.has_fullscreen_video()) {
            if (self.script_frame) self.consume_control_input();
            const ConfiguredRawKeyQuery raw = [&self](std::int32_t key, KeyQuery query) {
                return self.effective_key(key, query);
            };
            const bool active_skip = ordinary_skip_active(self.skip) || self.debug_skip_target != 0;
            // The explicit non-frame decision is an embedding API input. It
            // keeps its established role0 behavior; native role1 skip always
            // consumes the actual configured raw key bank instead.
            const bool explicit_decision = !self.script_frame && self.script_decision
                && self.fullscreen_video_skip == VideoSkipPolicy::advance_or_active_skip;
            if (explicit_decision || video_skip_requested(self.fullscreen_video_skip,
                self.key_configuration, raw, active_skip)) {
                if (self.platform_movie) self.leave_fullscreen_video();
                else {
                    self.video->skip(*self.fullscreen_video);
                    self.advance_video(self.script_now);
                }
            }
            self.script_stepping = false; self.pumping = false;
            return 0;
        }
        if (self.script_frame) {
            if (self.scene_transition) {
                self.consume_control_input();
                if (self.scene_transition && self.scene_transition->input
                    && (self.configured_decide(0) || ordinary_skip_active(self.skip)))
                    self.advance_scene_transition(self.script_now, SceneTransitionAdvance::decide);
                self.script_stepping = false; self.pumping = false;
                return 0;
            }
            if (self.script.status()==6 && self.backlog_previous_status) {
                if (self.configured_decide(6) || self.backlog_view->execute(self.configured_decide(7),self.configured_decide(8)))
                    self.leave_backlog_menu();
                self.script_stepping=false; self.pumping=false; return 0;
            }
            if (self.script.status() == 5) {
                if (self.configured_decide(4)) self.restore_project_hide();
                self.script_stepping = false; self.pumping = false;
                return 0;
            }
            self.consume_control_input();
            if (self.consume_avoid_input()) {
                self.script_frame_avoided = true;
                self.script_stepping = false; self.pumping = false;
                return 0;
            }
            std::size_t phases = 0;
            do {
                if (++phases > self.pump_budget + 32)
                    throw std::length_error("script frame phase cycle exceeds project budget");
                if (self.consume_running_script() == ScriptConsumption::command_pause) break;
                if (self.script.status() == 0 || self.script.status() == 15) break;
                if ((self.script.status() == 1 || self.script.status() == 3)
                    && !(self.script.status() == 3 && self.debug_skip_target)) {
                    if (self.consume_raw_keys() == key_events::PumpResult::dispatch_stopped) {
                        self.script_frame_stopped = true;
                        break;
                    }
                    if ((self.script.status() == 1 || self.script.status() == 3)
                        && self.check_configured_menus()) break;
                }
                if (self.script.status() == 5 || self.script.status() == 6) break;
                if (self.consume_debug_skip()) break; // Input handlers can install a target.
                const bool decision = self.script.status() == 1 && self.configured_decide(0);
                self.poll_script_waits(decision);
            } while (!self.retired && self.script.status() == 0);
        } else {
            if (self.scene_transition) {
                if (self.scene_transition->input && (self.script_decision || ordinary_skip_active(self.skip)))
                    self.advance_scene_transition(self.script_now, SceneTransitionAdvance::decide);
                self.script_stepping = false; self.pumping = false;
                return 0;
            }
            self.poll_script_waits(self.script_decision);
            self.consume_running_script();
        }
        self.script_stepping = false; self.pumping = false; return 0;
    }
    void observe_program_read() {
        const auto& tag = command_frames.back();
        if (!read_tracking.enabled() || tag.name == "alreadyread") return;
        const auto position = script.position();
        if (!position.index) throw std::logic_error("consumed program block has no index");
        const auto index = static_cast<std::int32_t>(position.index - 1);
        const bool was_read = read_tracking.is_read(position.file, index);
        const bool stopping = !was_read && !skip.unread && skip.command_skip;
        const bool changing = read_tracking.last_already_read() != was_read;
        std::optional<VariableStore> staged_variables;
        if (stopping || changing) {
            staged_variables.emplace(variables);
            if (stopping) staged_variables->set("s.status.commandskip", std::int32_t{0});
            if (changing) staged_variables->set("s.status.alreadyread", std::int32_t{was_read ? 1 : 0});
        }
        auto next_skip = skip;
        const auto effects = read_tracking.observe_program_block(position.file, index, tag.name, next_skip);
        if (staged_variables) variables = std::move(*staged_variables);
        skip = next_skip;
        if (effects.command_skip_stopped)
            consume_mode_transition(ModeEventKind::command_skip, true, false);
    }
    static int get_script_status(lua_State* state) {
        const auto value = engine(state).script.status();
        lua_pushnumber(state, value); return 1;
    }
    static int set_debug_skip(lua_State* state) {
        auto& self = engine(state);
        if (self.avoid_active)
            throw std::logic_error("debug-skip mutation during operational avoid is unsupported");
        if (self.scene_transition)
            throw std::logic_error("debug-skip mutation during a Scene transition is unsupported");
        if (self.loading_asb_program)
            throw std::logic_error("debug skip update during program loading is unsupported");
        if (lua_type(state, 2) != LUA_TTABLE) {
            self.write_direct_lua_log(state, 1, u8"debugSkip\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059");
            return 0;
        }
        self.debug_skip_request = {};
        lua_pushnil(state);
        while (lua_next(state, 2)) {
            if (lua_type(state, -2) == LUA_TSTRING) {
                const auto name = string_arg(state, -2);
                if ((name == "index" || name == "line") && lua_type(state, -1) == LUA_TNUMBER) {
                    if (name == "index") self.debug_skip_request.index = lua_tonumber(state, -1);
                    else self.debug_skip_request.line = lua_tonumber(state, -1);
                } else if (name == "label" && lua_type(state, -1) == LUA_TSTRING) {
                    if (string_arg(state, -1).size() > ScriptScheduler::maximum_label_bytes)
                        throw std::length_error("debug skip label exceeds 128 bytes");
                    self.debug_skip_request.label = std::string(string_arg(state, -1));
                }
            }
            lua_pop(state, 1);
        }
        const auto target = resolve_debug_skip(self.script, self.debug_skip_request,
            [&](std::string_view file, std::string_view label) { return self.script.program_label(file, label); },
            self.asb_identifier_policy);
        if (target) self.debug_skip_target = target->index;
        else if (self.debug_skip_request.index || self.debug_skip_request.line || self.debug_skip_request.label) {
            self.record("debug_skip_target_missing", self.script.selected_id(), "no registered target; prior target retained");
            self.write_direct_lua_log(state, 1, u8"debugSkip\u306e\u30bf\u30fc\u30b2\u30c3\u30c8\u3092\u898b\u3064\u3051\u3089\u308c\u307e\u305b\u3093\u3067\u3057\u305f\u3002line\u30d1\u30e9\u30e1\u30fc\u30bf\u307e\u305f\u306flabel\u30d1\u30e9\u30e1\u30fc\u30bf\u3092\u78ba\u8a8d\u3057\u3066\u304f\u3060\u3055\u3044");
        }
        return 0;
    }
    bool consume_debug_skip() {
        const auto action = debug_skip_action(debug_skip_target, script);
        if (action == DebugSkipAction::release_time_wait) script.release_debug_wait();
        if (action != DebugSkipAction::complete) return false;
        debug_skip_target = 0;
        reconstruct_debug_skip();
        notify_handler(3); // onDebugSkipOut uses the live slot after replay.
        return true;
    }
    static int set_script_status(lua_State* state) {
        auto& self = engine(state);
        if (self.loading_asb_program)
            throw std::logic_error("script status update during ASB loading is unsupported");
        if (lua_gettop(state) != 2)
            throw std::invalid_argument("setScriptStatus expects one explicit finite int32-range number");
        if (lua_type(state, 2) != LUA_TNUMBER) {
            self.record("invalid_argument", "setScriptStatus", "setScriptStatus expects a number");
            self.write_direct_lua_log(state, 1,
                u8"setScriptStatus\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059");
            return 0;
        }
        if (self.exec_menu_transition) throw std::logic_error("pending exec menu owns script status");
        if (self.backlog_previous_status && self.script.status()==6)
            throw std::logic_error("active backlog menu owns script status");
        if (self.avoid_active)
            throw std::logic_error("script status mutation during operational avoid is unsupported");
        self.script.set_status(normalize_key_number(lua_tonumber(state, 2)));
        // The Lua wrapper writes silently. Keep project notification bookkeeping
        // aligned so the next step cannot manufacture a delayed wait transition.
        self.click_waiting = self.script.status() == 1;
        if (self.script.status() == 15 && self.variable_persistence)
            self.variable_persistence->save(self.variables, self.read_tracking, true);
        return 0;
    }
    static int wait_reason_result(lua_State* state) {
        const auto& frame = context(state).wait_reason_frames.back();
        lua_newtable(state);
        if (frame.deadline) number(state, "time", *frame.deadline);
        if (frame.text_display) number(state, "textTween", 1);
        if (frame.text_clear) number(state, "textClearTween", 1);
        if (!frame.sound.empty()) {
            lua_pushlstring(state, frame.sound.data(), frame.sound.size());
            lua_setfield(state, -2, "sound");
        }
        if (frame.video) {
            lua_pushlstring(state, frame.video->data(), frame.video->size());
            lua_setfield(state, -2, "video");
        }
        return 1;
    }
    static int get_script_wait_reason(lua_State* state) {
        auto& self = engine(state);
        const auto depth = self.wait_reason_frames.size();
        if (depth == 32) throw std::length_error("script wait reason return depth exceeds 32");
        self.wait_reason_frames.push_back({self.script.time_wait() ? self.script.deadline() : std::nullopt,
            self.script.sound_wait() ? self.script.sound_wait()->name : std::string{},
            self.script.text_wait() == ScriptTextWait::display,
            self.script.text_wait() == ScriptTextWait::clear,
            self.script.video_wait() ? std::optional<std::string>(self.script.video_wait()->name) : std::nullopt});
        lua_rawgeti(state, LUA_REGISTRYINDEX, self.wait_reason_trampoline);
        const int status = lua_pcall(state, 0, 1, 0);
        self.wait_reason_frames.resize(depth);
        if (status != 0) return lua_error(state);
        return 1;
    }
    void validate_query_id() const {
        if (script_query_file.size() > ScriptScheduler::maximum_id_bytes)
            throw std::invalid_argument("script query ID exceeds 256 bytes");
        for (const unsigned char byte : script_query_file)
            if (byte < 0x20 || byte > 0x7e)
                throw std::invalid_argument("script query ID must be printable ASCII without NUL");
    }
    void default_query_id() {
        if (script_query_file.empty()) script_query_file.assign(script.selected_id());
        validate_query_id();
    }
    static void push_script_block(lua_State* state, const ScriptTag& block) {
        lua_newtable(state);
        lua_pushlstring(state, block.name.data(), block.name.size());
        lua_setfield(state, -2, "command");
        number(state, "line", block.line);
        lua_newtable(state);
        for (const auto& field : block.parameters) {
            lua_pushlstring(state, field.first.data(), field.first.size());
            lua_pushlstring(state, field.second.data(), field.second.size());
            lua_rawset(state, -3);
        }
        lua_setfield(state, -2, "parameter");
    }
    static int script_query_result(lua_State* state) {
        auto& self = context(state);
        const auto& block = self.script_query_frames.back().block;
        if (block) push_script_block(state, *block);
        else lua_newtable(state);
        return 1;
    }
    static int get_script_block(lua_State* state) {
        auto& self = engine(state);
        if (lua_gettop(state) != 2)
            throw std::invalid_argument("getScriptBlock expects one explicit file/index table");
        if (lua_type(state, 2) != LUA_TTABLE) {
            self.write_direct_lua_log(state, 1,
                u8"getScriptBlock\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059");
            lua_newtable(state);
            return 1;
        }
        if (lua_getmetatable(state, 2)) {
            lua_pop(state, 1); throw std::invalid_argument("getScriptBlock does not accept metatable input");
        }
        self.script_query_file.clear();
        std::int32_t index = 0;
        lua_pushnil(state);
        while (lua_next(state, 2)) {
            if (lua_type(state, -2) == LUA_TSTRING) {
                const auto field = c_string_prefix(string_arg(state, -2));
                if (field == "file" && lua_type(state, -1) == LUA_TSTRING)
                    self.script_query_file.assign(string_arg(state, -1));
                else if (field == "index" && lua_type(state, -1) == LUA_TNUMBER)
                    index = normalize_key_number(lua_tonumber(state, -1));
            }
            lua_pop(state, 1);
        }
        self.default_query_id();
        if (self.script_query_frames.size() == 32) throw std::length_error("script query return depth exceeds 32");
        self.script_query_frames.push_back({self.script_query_file, std::nullopt});
        auto& frame = self.script_query_frames.back();
        self.ensure_script_program(frame.file);
        frame.block = index < 0 ? std::nullopt : self.script.program_block(frame.file, static_cast<std::size_t>(index));
        if (!frame.block) {
                self.record("script_block_not_found", frame.file, "registered block index was not found");
                self.write_direct_lua_log(state, 1,
                    u8"getScriptBlock\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059\u3002\u6307\u5b9a\u3055\u308c\u305f\u30d5\u30a1\u30a4\u30eb\u307e\u305f\u306f\u30d6\u30ed\u30c3\u30af\u306f\u898b\u3064\u304b\u308a\u307e\u305b\u3093");
        }
        lua_rawgeti(state, LUA_REGISTRYINDEX, self.script_query_trampoline);
        const int status = lua_pcall(state, 0, 1, 0);
        if (status != 0) return lua_error(state);
        return 1;
    }
    static int get_script_size(lua_State* state) {
        auto& self = engine(state);
        if (lua_gettop(state) != 2)
            throw std::invalid_argument("getScriptSize expects one explicit string program ID");
        if (lua_type(state, 2) != LUA_TSTRING) {
            self.write_direct_lua_log(state, 1,
                u8"getScriptSize\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059");
            return empty_host_object(state);
        }
        self.script_query_file.assign(c_string_prefix(string_arg(state, 2))); self.default_query_id();
        if (self.script_query_frames.size() == 32) throw std::length_error("script query return depth exceeds 32");
        self.script_query_frames.push_back({self.script_query_file, std::nullopt});
        auto& frame = self.script_query_frames.back();
        self.ensure_script_program(frame.file);
        const auto count = self.script.program_size(frame.file);
        if (!count) {
            self.record("script_not_found", frame.file, "registered script program was not found");
            self.write_direct_lua_log(state, 1,
                u8"getScriptSize\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059\u3002\u6307\u5b9a\u3055\u308c\u305f\u30d5\u30a1\u30a4\u30eb\u306f\u898b\u3064\u304b\u308a\u307e\u305b\u3093");
            empty_host_object(state);
        } else lua_pushinteger(state, static_cast<lua_Integer>(*count));
        return 1;
    }
    template<int (*Callback)(lua_State*)> static int script_query_boundary(lua_State* state) {
        auto& self = context(state);
        const auto depth = self.script_query_frames.size();
        const int arguments = lua_gettop(state);
        if (!lua_checkstack(state, arguments + 3)) throw std::runtime_error("script query Lua stack limit exceeded");
        lua_pushlightuserdata(state, self.lua_context.get()); lua_pushcclosure(state, safe<Callback>, 1);
        for (int index = 1; index <= arguments; ++index) lua_pushvalue(state, index);
        const int status = lua_pcall(state, arguments, 1, 0);
        self.script_query_frames.resize(depth);
        if (status != 0) return lua_error(state);
        return 1;
    }
    static int script_stack_result(lua_State* state) {
        const auto& frames = context(state).script_stack_return_frames.back().frames;
        lua_newtable(state);
        for (std::size_t index = 0; index < frames.size(); ++index) {
            const auto& frame = frames[index];
            lua_newtable(state);
            lua_pushlstring(state, frame.file.data(), frame.file.size());
            lua_setfield(state, -2, "file");
            number(state, "index", frame.index);
            lua_newtable(state);
            const std::size_t origin = index + 1 == frames.size() ? 0 : 1;
            for (std::size_t item = 0; item < frame.reserved_commands.size(); ++item) {
                push_script_block(state, frame.reserved_commands[item]);
                lua_rawseti(state, -2, static_cast<int>(origin + item));
            }
            lua_setfield(state, -2, "reservedCommands");
            lua_rawseti(state, -2, static_cast<int>(index + 1));
        }
        return 1;
    }
    static int get_script_stack(lua_State* state) {
        auto& self = engine(state);
        if (lua_gettop(state) != 1) throw std::invalid_argument("getScriptStack expects no arguments");
        const auto depth = self.script_stack_return_frames.size();
        if (depth == 32) throw std::length_error("script stack return depth exceeds 32");
        {
            auto snapshot = self.script.inspect_stack(self.commands,
                ScriptScheduler::maximum_bytes - self.script_stack_return_bytes);
            if (snapshot.payload_bytes > ScriptScheduler::maximum_bytes - self.script_stack_return_bytes)
                throw std::length_error("active script stack returns exceed 16 MiB payload");
            self.script_stack_return_frames.push_back(std::move(snapshot));
            self.script_stack_return_bytes += self.script_stack_return_frames.back().payload_bytes;
        }
        lua_rawgeti(state, LUA_REGISTRYINDEX, self.script_stack_return_trampoline);
        const int status = lua_pcall(state, 0, 1, 0);
        self.script_stack_return_bytes -= self.script_stack_return_frames.back().payload_bytes;
        self.script_stack_return_frames.resize(depth);
        if (status != 0) return lua_error(state);
        return 1;
    }
    static int set_script_stack(lua_State* state) {
        auto& self = engine(state);
        if (self.avoid_active)
            throw std::logic_error("script position mutation during operational avoid is unsupported");
        if (self.loading_asb_program)
            throw std::logic_error("script position update during ASB loading is unsupported");
        if (lua_gettop(state) != 2)
            throw std::invalid_argument("setScriptStack expects one explicit flat file/index table");
        if (lua_type(state, 2) != LUA_TTABLE) {
            self.write_direct_lua_log(state, 1,
                u8"setScriptStack\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059");
            return 0;
        }
        if (lua_getmetatable(state, 2)) {
            lua_pop(state, 1); throw std::invalid_argument("setScriptStack does not accept metatable input");
        }
        self.script_position_file.clear();
        bool have_file = false;
        std::optional<std::size_t> index;
        lua_pushnil(state);
        while (lua_next(state, 2)) {
            if (lua_type(state, -2) == LUA_TSTRING) {
                const auto key = c_string_prefix(string_arg(state, -2));
                if (key == "file" && lua_type(state, -1) == LUA_TSTRING) {
                    self.script_position_file.assign(string_arg(state, -1)); have_file = true;
                } else if (key == "index" && lua_type(state, -1) == LUA_TNUMBER) {
                    const auto value = normalize_key_number(lua_tonumber(state, -1));
                    if (value < 0) throw std::invalid_argument("setScriptStack index must be nonnegative after truncation");
                    index = static_cast<std::size_t>(value);
                }
            }
            lua_pop(state, 1);
        }
        self.script.set_position(have_file ? std::optional<std::string_view>(self.script_position_file) : std::nullopt, index);
        return 0;
    }
    static int lua_pump(lua_State* state) {
        auto& self = context(state);
        if (lua_gettop(state) > 1 || (lua_gettop(state) == 1 && lua_type(state, 1) != LUA_TNUMBER))
            throw std::invalid_argument("pumpCommands expects an optional integer budget");
        const auto budget = lua_gettop(state) ? lua_tonumber(state, 1) : 256;
        if (budget < 1 || budget > 4096 || budget != std::floor(budget))
            throw std::invalid_argument("command pump budget must be an integer from 1 to 4096");
        self.pump_budget = static_cast<std::size_t>(budget);
        return pump_operation(state);
    }
    template<int (*Callback)(lua_State*)>
    static int command_boundary(lua_State* state) {
        auto& self = context(state);
        const auto frames = self.command_frames.size();
        const auto was_pumping = self.pumping;
        const auto old_budget = self.pump_budget;
        const auto old_pumped = self.pumped;
        const int arguments = lua_gettop(state);
        if (!lua_checkstack(state, arguments + 3)) throw std::runtime_error("command Lua stack limit exceeded");
        lua_pushlightuserdata(state, self.lua_context.get()); lua_pushcclosure(state, safe<Callback>, 1);
        for (int index = 1; index <= arguments; ++index) lua_pushvalue(state, index);
        const int status = lua_pcall(state, arguments, LUA_MULTRET, 0);
        self.command_frames.resize(frames); self.pumping = was_pumping;
        self.pump_budget = old_budget; self.pumped = old_pumped;
        if (status != 0) return lua_error(state);
        return lua_gettop(state) - arguments;
    }
    static int set_tag_filter(lua_State* state) {
        auto& self = engine(state);
        if (lua_type(state, 2) != LUA_TTABLE) {
            self.record("invalid_argument", "", "setTagFilter expects a table");
            self.write_direct_lua_log(state, 1,
                u8"setTagFilter\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059"); return 0;
        }
        lua_pushvalue(state, 2);
        const int replacement = self.retain_lua_reference(state);
        const int old = self.tag_filter; self.tag_filter = replacement;
        if (old != LUA_NOREF) self.release_lua_reference(state, old);
        return 0;
    }
    static std::string variable_lua_context(lua_State* state, const char* operation) {
        // Sl only inspects existing frames; it neither pushes a function nor
        // builds a Lua table. No owned C++ temporary spans these Lua queries.
        lua_Debug caller{};
        bool found = false;
        for (int depth = 1; depth <= 32 && lua_getstack(state, depth, &caller); ++depth) {
            if (!lua_getinfo(state, "Sl", &caller)) continue;
            if (caller.what && caller.what[0] == 'C') continue;
            found = true; break;
        }
        const char* source = found && caller.source ? caller.source : "";
        // A literal chunk source can contain the whole Lua program. Only
        // named file/chunk labels are eligible for this bounded diagnostic.
        if (source[0] == '@' || source[0] == '=') ++source;
        else source = found ? "<chunk>" : "<unknown>";
        std::string label;
        for (std::size_t index = 0; source[index] && index < 64; ++index) {
            const auto byte = static_cast<unsigned char>(source[index]);
            label += byte >= 0x20 && byte <= 0x7e ? static_cast<char>(byte) : '?';
        }
        return " [lua=" + std::string(operation) + " caller=" + label + ':'
            + std::to_string(found ? caller.currentline : -1) + ']';
    }
    static int expression_value(lua_State* state) {
        auto& self = engine(state);
        if (lua_type(state, 2) != LUA_TSTRING) {
            self.write_direct_lua_log(state, 1,
                u8"var\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059");
            return empty_host_object(state);
        }
        try {
            self.return_frames.push_back(self.expression_text(c_string_prefix(string_arg(state, 2))));
        } catch (const std::invalid_argument& error) {
            const auto caller = variable_lua_context(state, "engine.var");
            throw std::invalid_argument(std::string(error.what()) + caller);
        } catch (const std::length_error& error) {
            const auto caller = variable_lua_context(state, "engine.var");
            throw std::length_error(std::string(error.what()) + caller);
        }
        return push_owned_return(state);
    }
    static int push_owned_return(lua_State* state) {
        const auto& value = context(state).return_frames.back();
        lua_pushlstring(state, value.data(), value.size()); return 1;
    }
    template<std::size_t Index> static int return_boundary(lua_State* state) {
        auto& self = context(state);
        if (self.return_depth >= 32) throw std::length_error("nested string return depth exceeds 32");
        const auto frames = self.return_frames.size(), depth = self.return_depth;
        const int arguments = lua_gettop(state);
        if (!lua_checkstack(state, arguments + 2)) throw std::runtime_error("string return Lua stack limit exceeded");
        lua_rawgeti(state, LUA_REGISTRYINDEX, self.return_trampolines[Index]);
        for (int index = 1; index <= arguments; ++index) lua_pushvalue(state, index);
        ++self.return_depth;
        const int status = lua_pcall(state, arguments, LUA_MULTRET, 0);
        self.return_frames.resize(frames); self.return_depth = depth;
        if (status != 0) return lua_error(state);
        return lua_gettop(state) - arguments;
    }
    std::string expression_text(std::string_view source) {
        return script_value_text(evaluate_expression(source,
            [this](std::string_view name) { return variables.resolve(name); }));
    }
    static int set_variable(lua_State* state) {
        auto& self = context(state);
        const int arguments = lua_gettop(state);
        if (arguments < 2 || arguments > 3)
            throw std::invalid_argument("setVariable expects name, value and optional target");
        self.magic_name.assign(string_arg(state, 1));
        VariableTarget target = VariableTarget::main;
        if (arguments == 3) {
            const auto name = string_arg(state, 3);
            if (name == "current") target = VariableTarget::current;
            else if (name != "main") throw std::invalid_argument("variable target must be main or current");
        }
        if (lua_type(state, 2) == LUA_TNUMBER) {
            const double value = lua_tonumber(state, 2);
            if (!std::isfinite(value) || value != std::floor(value)
                || value < std::numeric_limits<std::int32_t>::min()
                || value > std::numeric_limits<std::int32_t>::max())
                throw std::invalid_argument("variable number must be an int32 integer");
            self.variable_scratch = static_cast<std::int32_t>(value);
        } else if (lua_type(state, 2) == LUA_TSTRING)
            self.variable_scratch = std::string(string_arg(state, 2));
        else throw std::invalid_argument("variable value must be an integer or ASCII string");
        try { self.variables.set(self.magic_name, std::move(*self.variable_scratch), target); }
        catch (const std::invalid_argument& error) {
            const auto caller = variable_lua_context(state, "setVariable");
            throw std::invalid_argument(std::string(error.what()) + caller);
        } catch (const std::length_error& error) {
            const auto caller = variable_lua_context(state, "setVariable");
            throw std::length_error(std::string(error.what()) + caller);
        }
        return 0;
    }
    static int peek_variable(lua_State* state) {
        auto& self = context(state);
        if (lua_gettop(state) != 1) throw std::invalid_argument("peekVariable expects one name");
        self.variable_scratch = self.variables.peek(string_arg(state, 1));
        if (!self.variable_scratch) lua_pushnil(state);
        else if (const auto* number = std::get_if<std::int32_t>(&*self.variable_scratch))
            lua_pushinteger(state, *number);
        else {
            self.return_frames.push_back(std::move(std::get<std::string>(*self.variable_scratch)));
            return push_owned_return(state);
        }
        return 1;
    }
    static int push_variable_scope(lua_State* state) {
        if (lua_gettop(state)) throw std::invalid_argument("pushVariableScope expects no arguments");
        auto& self = context(state);
        if (self.script.call_depth()) throw std::logic_error("script call stack owns local variable scopes");
        self.variables.push_scope(); return 0;
    }
    static int pop_variable_scope(lua_State* state) {
        if (lua_gettop(state)) throw std::invalid_argument("popVariableScope expects no arguments");
        auto& self = context(state);
        if (self.script.call_depth()) throw std::logic_error("script call stack owns local variable scopes");
        self.variables.pop_scope(); return 0;
    }
    static int set_event_filter(lua_State* state) {
        auto& self = engine(state);
        if (lua_type(state, 2) != LUA_TFUNCTION) {
            self.record("invalid_argument", "", "setEventFilter expects a function");
            self.write_direct_lua_log(state, 1,
                u8"setEventFilter\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059"); return 0;
        }
        lua_pushvalue(state, 2);
        const int replacement = self.retain_lua_reference(state);
        const int old = self.event_filter; self.event_filter = replacement;
        if (old != LUA_NOREF) self.release_lua_reference(state, old);
        return 0;
    }
    static int handler_slot(std::string_view name) {
        if (name == "onEnterFrame") return 0;
        if (name == "onClickWait" || name == "onClickWaitIn") return 1;
        if (name == "onClickWaitOut") return 2;
        if (name == "onDebugSkipOut") return 3;
        if (name == "onSave") return 4;
        if (name == "onLoad") return 5;
        if (name == "onInputEvent") return 6;
        return -1;
    }
    static void validate_handler_path(std::string_view path) {
        if (path.size() > 1024 || path.find('\0') != path.npos)
            throw std::invalid_argument("handler path exceeds project bounds");
        if (path.empty()) return;
        std::size_t start = 0;
        while (start < path.size()) {
            const auto end = path.find('.', start);
            const auto part = path.substr(start, end == path.npos ? path.size() - start : end - start);
            if (part.empty() || part.size() > 128)
                throw std::invalid_argument("handler path has empty/oversized/excessive components");
            for (const auto c : part) if (static_cast<unsigned char>(c) < 32 || c == 127)
                throw std::invalid_argument("handler path contains control bytes");
            if (end == path.npos) return;
            start = end + 1;
        }
        throw std::invalid_argument("handler path ends with a dot");
    }
    static int set_event_handler(lua_State* state) {
        auto& self = engine(state);
        if (lua_type(state, 2) != LUA_TTABLE) {
            self.record("invalid_argument", "", "setEventHandler expects a table");
            self.write_direct_lua_log(state, 1,
                u8"setEventHandler\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059"); return 0;
        }
        self.staged_event_handlers = self.event_handlers;
        lua_pushnil(state);
        while (lua_next(state, 2)) {
            if (lua_type(state, -2) == LUA_TSTRING && lua_type(state, -1) == LUA_TSTRING) {
                const auto name = c_string_prefix(string_arg(state, -2));
                const int slot = handler_slot(name);
                if (slot >= 0) {
                    validate_handler_path(string_arg(state, -1));
                    self.staged_event_handlers[slot].assign(string_arg(state, -1));
                }
            }
            lua_pop(state, 1);
        }
        self.event_handlers.swap(self.staged_event_handlers); return 0;
    }
    static void push_named_function(lua_State* state, std::string_view path) {
        lua_pushvalue(state, LUA_GLOBALSINDEX);
        std::size_t start = 0;
        while (start < path.size()) {
            const auto end = path.find('.', start);
            const auto size = end == path.npos ? path.size() - start : end - start;
            lua_pushlstring(state, path.data() + start, size);
            lua_gettable(state, -2); lua_remove(state, -2);
            if (end == path.npos) break;
            start = end + 1;
        }
        if (lua_type(state, -1) != LUA_TFUNCTION)
            throw std::invalid_argument("Lua function path does not resolve to a function");
    }
    static int handler_operation(lua_State* state) {
        auto& self = context(state);
        push_named_function(state, self.callback_frames.back().path);
        lua_rawgeti(state, LUA_REGISTRYINDEX, self.engine_reference);
        const auto& parameters = self.callback_frames.back().parameters;
        if (parameters.empty()) lua_call(state, 1, 0);
        else {
            lua_newtable(state);
            for (const auto& field : parameters) {
                lua_pushlstring(state, field.first.data(), field.first.size());
                lua_pushlstring(state, field.second.data(), field.second.size());
                lua_rawset(state, -3);
            }
            lua_call(state, 2, 0);
        }
        return 0;
    }
    static int lua_call_operation(lua_State* state) {
        auto& self = context(state);
        const auto& parameters = self.lua_call_frames.back().parameters;
        push_named_function(state, parameters.at("function"));
        lua_rawgeti(state, LUA_REGISTRYINDEX, self.engine_reference);
        lua_newtable(state);
        for (const auto& field : parameters) {
            lua_pushlstring(state, field.first.data(), field.first.size());
            lua_pushlstring(state, field.second.data(), field.second.size());
            lua_rawset(state, -3);
        }
        lua_call(state, 2, 0); return 0;
    }
    void call_lua_command() {
        const auto depth = lua_call_frames.size();
        if (depth >= 32) throw std::length_error("calllua nesting exceeds 32");
        const int base = lua_gettop(lua);
        try {
            lua_call_frames.push_back(command_frames.back());
            auto& tag = lua_call_frames.back();
            tag.parameters.try_emplace("function", "");
            validate_tag(tag);
            validate_handler_path(tag.parameters.at("function"));
            ++lua_call_count;
            LuaCharsetScope charset_scope(*lua_context,tag.string_charset);
            lua_rawgeti(lua, LUA_REGISTRYINDEX, lua_call_trampoline);
            const int status = lua_pcall(lua, 0, 0, 0);
            if (status != 0) {
                ++lua_call_failures;
                const auto error = lua_type(lua, -1) == LUA_TSTRING
                    ? string_arg(lua, -1) : std::string_view("non-string calllua error");
                record("calllua_error", tag.source, error);
                scratch = tag.source + "(" + std::to_string(tag.line) + "): calllua "
                    + tag.parameters.at("function") + ": " + std::string(error);
            }
            lua_settop(lua, base);
            lua_call_frames.resize(depth);
            // Release the call snapshot before a log sink can reenter Lua.
            if (status != 0) write_host_log(1, scratch);
        } catch (...) {
            lua_settop(lua, base);
            lua_call_frames.resize(depth);
            throw;
        }
    }
    void notify_handler(int slot, const std::map<std::string, std::string>* parameters = nullptr) {
        if (event_handlers[slot].empty()) return;
        const auto depth = callback_frames.size();
        if (depth >= 32) throw std::length_error("event callback nesting exceeds 32");
        callback_frames.push_back({slot, event_handlers[slot], parameters ? *parameters : std::map<std::string, std::string>{}});
        const int base = lua_gettop(lua);
        try {
            lua_rawgeti(lua, LUA_REGISTRYINDEX, handler_trampoline);
            const int status = lua_pcall(lua, 0, 0, 0);
            if (status != 0) {
                const auto error = lua_type(lua, -1) == LUA_TSTRING
                    ? string_arg(lua, -1) : std::string_view("non-string handler error");
                record("event_handler_error", callback_frames.back().path, error);
                if (slot >= 4) {
                    constexpr std::array<const char*, 3> names{"onSave", "onLoad", "onInputEvent"};
                    scratch = std::string("[Lua] ") + names[slot - 4] + ": " + std::string(error);
                } else {
                    constexpr std::array<const char*, 4> names{
                        "onEnterFrame", "onClickWaitIn", "onClickWaitOut", "luaOnDebugSkipOut"};
                    scratch = std::string("[Lua] ") + names[slot] + " "
                        + callback_frames.back().path + ": " + std::string(error);
                }
            }
            lua_settop(lua, base); callback_frames.resize(depth);
            if (status != 0) {
                // Clear the then-live slot only after the normal host log completes.
                write_host_log(1, scratch);
                event_handlers[slot].clear();
            }
        } catch (...) {
            lua_settop(lua, base); callback_frames.resize(depth); throw;
        }
    }
    template<int Slot>
    static int external_notification(lua_State* state) {
        auto& self = context(state);
        self.notify_handler(Slot, &self.event_frames.back().parameters); return 0;
    }
    template<int Slot>
    static int file_notification(lua_State* state) {
        if (lua_gettop(state) != 1 || lua_type(state, 1) != LUA_TSTRING)
            throw std::invalid_argument("file notification expects one string");
        auto& self = context(state);
        const auto file = string_arg(state, 1);
        if constexpr (Slot == 4) { if (file.empty()) return 0; }
        if (file.size() > 16384) throw std::length_error("file notification exceeds value budget");
        if (self.event_frames.size() >= 32) throw std::length_error("event nesting exceeds 32");
        self.event_frames.emplace_back();
        self.event_frames.back().parameters.emplace("file", std::string(file));
        validate_event(self.event_frames.back());
        self.notify_handler(Slot, &self.event_frames.back().parameters); return 0;
    }
    static int input_notification(lua_State* state) {
        if (lua_gettop(state) != 1 || lua_type(state, 1) != LUA_TTABLE)
            throw std::invalid_argument("input notification expects one raw string-map table");
        auto& self = context(state);
        if (self.event_frames.size() >= 32) throw std::length_error("event nesting exceeds 32");
        self.event_frames.emplace_back();
        auto& event = self.event_frames.back();
        lua_pushnil(state);
        while (lua_next(state, 1)) {
            if (lua_type(state, -2) != LUA_TSTRING || lua_type(state, -1) != LUA_TSTRING)
                throw std::invalid_argument("input notification requires raw string keys and values");
            self.self_field(event.parameters, state); validate_event(event);
            lua_pop(state, 1);
        }
        self.notify_handler(6, &event.parameters); return 0;
    }
    void change_wait(bool waiting) {
        if (click_waiting == waiting) return;
        click_waiting = waiting; notify_handler(waiting ? 1 : 2);
    }
    static int enter_frame(lua_State* state) { context(state).notify_handler(0); return 0; }
    static int debug_skip_out(lua_State* state) { context(state).notify_handler(3); return 0; }
    static int host_click_wait(lua_State* state) {
        auto& self = context(state); self.change_wait(self.pending_wait); return 0;
    }
    static int set_click_wait(lua_State* state) {
        if (lua_gettop(state) != 1 || lua_type(state, 1) != LUA_TBOOLEAN)
            throw std::invalid_argument("setClickWaiting expects a boolean");
        auto& self = context(state);
        if (self.script.started() && self.script.status() != 15)
            throw std::logic_error("active script owns click-wait notifications");
        self.change_wait(lua_toboolean(state, 1) != 0); return 0;
    }
    static int event_filter_operation(lua_State* state) {
        auto& self = context(state);
        lua_rawgeti(state, LUA_REGISTRYINDEX, self.event_filter);
        lua_rawgeti(state, LUA_REGISTRYINDEX, self.engine_reference);
        const auto& event = self.event_frames.back();
        lua_pushlstring(state, event.name.data(), event.name.size());
        lua_newtable(state);
        for (const auto& field : event.parameters) {
            lua_pushlstring(state, field.first.data(), field.first.size());
            lua_pushlstring(state, field.second.data(), field.second.size()); lua_rawset(state, -3);
        }
        lua_call(state, 3, 1); return 1;
    }
    bool process_event() {
        const auto& event = event_frames.back();
        if (event.name.empty()) return true;
        if (event_filter != LUA_NOREF) {
            LayerStagePauseScope pause_stage(*this);
            const int base = lua_gettop(lua);
            LuaCharsetScope charset_scope(*lua_context,lua_reference_charset(event_filter));
            lua_rawgeti(lua, LUA_REGISTRYINDEX, event_filter_trampoline);
            const int status = lua_pcall(lua, 0, 1, 0);
            if (status != 0) {
                if (lua_type(lua, -1) != LUA_TSTRING)
                    throw std::runtime_error("non-string event filter errors are unsupported");
                record("event_filter_error", event.name, string_arg(lua, -1));
                scratch = "[Lua] EventFilter " + event.name + ": " + std::string(string_arg(lua, -1));
            } else {
                if (lua_type(lua, -1) != LUA_TNUMBER)
                    throw std::invalid_argument("event filter must return a finite int32 number");
                const auto action = event_filter_action(normalize_key_number(lua_tonumber(lua, -1)));
                lua_settop(lua, base);
                if (action != EventFilterAction::dispatch) return action == EventFilterAction::return_true;
            }
            lua_settop(lua, base);
            if (status != 0) write_host_log(1, scratch);
        }
        const auto file = event.parameters.find("file"), label = event.parameters.find("label");
        const auto handler = event.parameters.find("handler");
        if (handler != event.parameters.end() && file == event.parameters.end() && label == event.parameters.end()) {
            if (loading_asb_program)
                throw std::logic_error("handler event during script loading is unsupported");
            {
                ScriptTag command{handler->second, event.parameters, "", 0, false, true, event.string_charset};
                if (in_layer_stage) {
                    if (!stage_handler_floor) {
                        const auto floor = script.call_depth() + 1;
                        script.enter_event_handler(command, commands, variables);
                        stage_handler_floor = floor;
                    } else {
                        script.enter_event_handler(command, commands, variables, stage_handler_floor);
                    }
                } else {
                    script.enter_event_handler(command, commands, variables);
                }
            }
            finish_script_transfer();
        }
        if (file != event.parameters.end() || label != event.parameters.end()) {
            if (loading_asb_program || !script.started()
                || (script.status() != 0 && script.status() != 1 && script.status() != 3 && script.status() != 4
                    && script.status() != 15
                    && !(script.status() == 5 && hide_previous_status)
                    && !(script.status() == 6 && backlog_previous_status)))
                throw std::logic_error("event script transfer requires an owned running or waiting program outside loading");
            auto target_file = file == event.parameters.end() || file->second.empty()
                ? std::string(script.selected_id()) : file->second;
            const auto target_label = label == event.parameters.end() ? std::string_view{} : std::string_view(label->second);
            const auto call = event.parameters.find("call");
            const bool is_call = call != event.parameters.end() && call->second != "0";
            if (backlog_previous_status && !is_call)
                throw std::logic_error("jumping from an owned backlog callback is unsupported");
            const bool loaded = ensure_script_program(target_file);
            const bool selected = loaded && (is_call
                ? script.event_call(target_file, target_label, commands, variables)
                : script.event_jump(target_file, target_label, commands));
            if (!selected) {
                record("event_script_target_not_found", event.name, "event script file/label was not found");
                write_host_log(1, "event script file/label was not found");
                return true;
            }
            stage_handler_floor.reset();
            finish_script_transfer();
            if (handler != event.parameters.end()) {
                ScriptTag command{handler->second, event.parameters, "", 0, false, true, event.string_charset};
                commands.push(command);
            }
        }
        if (event_sink) event_sink(event);
        return false;
    }
    void parse_event(lua_State* state) {
        if (event_frames.size() >= 32) throw std::length_error("event nesting exceeds 32");
        event_frames.emplace_back();
        auto& event = event_frames.back();
        event.string_charset = lua_context->declared_charset;
        if (lua_type(state, 1) == LUA_TSTRING) event.name.assign(string_arg(state, 1));
        else if (lua_type(state, 1) == LUA_TTABLE) {
            lua_rawgeti(state, 1, 1);
            if (lua_type(state, -1) != LUA_TSTRING)
                throw std::invalid_argument("dispatchEvent expects a string name at raw index 1");
            event.name.assign(string_arg(state, -1)); lua_pop(state, 1);
            lua_pushnil(state);
            while (lua_next(state, 1)) {
                if (lua_type(state, -2) == LUA_TSTRING) {
                    if (lua_type(state, -1) != LUA_TSTRING)
                        throw std::invalid_argument("event parameters must be strings");
                    self_field(event.parameters, state);
                    validate_event(event);
                }
                lua_pop(state, 1);
            }
        } else throw std::invalid_argument("dispatchEvent expects a string or table");
        validate_event(event);
    }
    void self_field(std::map<std::string, std::string>& fields, lua_State* state) {
        magic_name.assign(string_arg(state, -2)); scratch.assign(string_arg(state, -1));
        fields.insert_or_assign(magic_name, scratch);
    }
    static int direct_event(lua_State* state) {
        auto& self = context(state); self.parse_event(state);
        lua_pushboolean(state, self.process_event()); return 1;
    }
    static int event_operation(lua_State* state) {
        auto& self = context(state); self.event_result = self.process_event(); return 0;
    }
    bool dispatch_mode_event(const ScriptTag& block) {
        if (layer_tween_sequence)
            throw std::logic_error("event handler cannot interrupt an owned tweenset collection");
        if (event_frames.size() >= 32) throw std::length_error("event nesting exceeds 32");
        if (!lua_checkstack(lua, 3)) throw std::runtime_error("event Lua stack limit exceeded");
        EventRecord owned{block.name, block.parameters, block.string_charset};
        validate_event(owned);
        const auto frames = event_frames.size(), callbacks = callback_frames.size();
        const int base = lua_gettop(lua);
        const bool was_running = running;
        event_frames.push_back(std::move(owned));
        running = true;
        lua_rawgeti(lua, LUA_REGISTRYINDEX, event_dispatch_trampoline);
        const int status = lua_pcall(lua, 0, 0, 0);
        event_frames.resize(frames); callback_frames.resize(callbacks);
        running = was_running;
        if (status != 0) {
            scratch.assign(lua_type(lua, -1) == LUA_TSTRING ? string_arg(lua, -1) : "non-string mode event error");
            lua_settop(lua, base); throw std::runtime_error(scratch);
        }
        const bool result = event_result;
        lua_settop(lua, base);
        return result;
    }
    static int event_pump_operation(lua_State* state) {
        auto& self = context(state);
        if (self.pumping_events) throw std::logic_error("event ingress pump is not reentrant");
        self.pumping_events = true; self.events_processed = 0;
        while (self.events_processed < self.event_budget && self.events.size()) {
            self.event_frames.push_back(self.events.pop_front());
            self.process_event(); self.event_frames.pop_back(); ++self.events_processed;
        }
        self.pumping_events = false; return 0;
    }
    template<int (*Callback)(lua_State*)>
    static int event_boundary(lua_State* state) {
        auto& self = context(state);
        const auto frames = self.event_frames.size(), callbacks = self.callback_frames.size();
        const int arguments = lua_gettop(state);
        if (!lua_checkstack(state, arguments + 3)) throw std::runtime_error("event Lua stack limit exceeded");
        lua_pushlightuserdata(state, self.lua_context.get()); lua_pushcclosure(state, safe<Callback>, 1);
        for (int index = 1; index <= arguments; ++index) lua_pushvalue(state, index);
        const int status = lua_pcall(state, arguments, LUA_MULTRET, 0);
        self.event_frames.resize(frames); self.callback_frames.resize(callbacks);
        if (status != 0) return lua_error(state);
        return lua_gettop(state) - arguments;
    }
    void external_event(int reference, const EventRecord* event = nullptr) {
        if (running) throw std::logic_error("Runtime execution is not reentrant");
        const auto frames = event_frames.size(), callbacks = callback_frames.size();
        if (event) { validate_event(*event); event_frames.push_back(*event); }
        const int base = lua_gettop(lua); running = true;
        lua_rawgeti(lua, LUA_REGISTRYINDEX, reference);
        const int status = lua_pcall(lua, 0, 0, 0);
        event_frames.resize(frames); callback_frames.resize(callbacks);
        running = false; pumping_events = false;
        if (status != 0) {
            scratch.assign(lua_type(lua, -1) == LUA_TSTRING ? string_arg(lua, -1) : "non-string event error");
            lua_settop(lua, base); throw std::runtime_error(scratch);
        }
        lua_settop(lua, base);
    }
    static int lua_register_command(lua_State* state) {
        auto& self = context(state);
        if (lua_gettop(state) != 2 || lua_type(state, 1) != LUA_TSTRING
            || (lua_type(state, 2) != LUA_TFUNCTION && lua_type(state, 2) != LUA_TNIL))
            throw std::invalid_argument("registerCommand expects name and function or nil");
        self.scratch.assign(string_arg(state, 1));
        validate_tag(ScriptTag{self.scratch, {}, {}, -1});
        const auto route = builtin_command_route(self.scratch);
        if (conditional_command(route)
            || route == "var" || route == "debug" || route == "debugprint" || route == "wait" || route == "skip" || route == "automode" || route == "lua"
            || route == "jump" || route == "call" || route == "return" || route == "exit" || route == "calllua" || route == "seplay" || route == "splay" || route == "sxfade"
            || route == "sestop" || route == "sefade" || route == "sepan"
            || route == "sstop" || route == "sfade" || route == "span"
            || sound_finish_command(route)
            || video_finish_command(route)
            || route == "setonpush" || route == "delonpush"
            || self.mode_events.handles(route)
            || self.window_events.handles(route)
            || route == "macroadd" || route == "macrodel" || route == "autosave"
            || route == "alreadyread"
            || route == "exec" || route == "keyconfig" || route == "avoid"
            || route == "voice" || route == "/voice" || route == "writebacklog" || route == "backlog" || route == "backloglayer" || route == "rp" || route == "stop" || route == "@"
            || route == "hide" || route == "rclick"
            || route == "chgmsg" || route == "/chgmsg" || route == "dialog"
            || route == "scein" || route == "sceout"
            || route == "tweenset" || route == "/tweenset"
            || route == "anime" || route == "video" || route == "lyshader"
            || ((route == "caption" || route == "mouse")
                && self.reference_commands.profile == ReferenceCommandProfile::android_arm64_rev3294))
            throw std::logic_error("command name belongs to a builtin subset");
        if (self.native_commands.count(self.scratch)) throw std::logic_error("command name belongs to a C++ handler");
        const auto old = self.lua_commands.find(self.scratch);
        const int old_reference = old == self.lua_commands.end() ? LUA_NOREF : old->second;
        if (lua_type(state, 2) != LUA_TNIL && old_reference == LUA_NOREF
            && self.lua_commands.size() + self.native_commands.size() >= 256)
            throw std::length_error("registered command count exceeds 256");
        if (lua_type(state, 2) == LUA_TNIL) self.lua_commands.erase(self.scratch);
        else {
            lua_pushvalue(state, 2);
            const int replacement = self.retain_lua_reference(state);
            try { self.lua_commands.insert_or_assign(self.scratch, replacement); }
            catch (...) { self.release_lua_reference(state, replacement); throw; }
        }
        if (old_reference != LUA_NOREF) self.release_lua_reference(state, old_reference);
        return 0;
    }
    static int external_tag(lua_State* state) { context(state).process_current(); return 0; }
    std::size_t external_operation(int callback_reference, const ScriptTag* tag, std::size_t budget) {
        if (running) throw std::logic_error("Runtime execution is not reentrant");
        const auto frame_base = command_frames.size();
        if (tag) { validate_tag(*tag); command_frames.push_back(*tag); }
        const int base = lua_gettop(lua);
        running = true; pump_budget = budget;
        lua_rawgeti(lua, LUA_REGISTRYINDEX, callback_reference);
        const int status = lua_pcall(lua, 0, 0, 0);
        // Stage/audio/frame callbacks can fail after the key phase publishes.
        // End that full frame even on error so the next frame consumes release.
        // Other external operations preserve an explicitly prepublished phase.
        if (script_frame) {
            key_input_phase_ready = false;
            touch_release.queued_wait.reset();
            touch_release.consuming_wait = false;
            if (status != 0) revoke_touch_release();
        }
        command_frames.resize(frame_base); running = false; pumping = false; script_stepping = false; script_frame = false;
        script_frame_pcm_frames = 0;
        script_block.reset();
        if (status != 0) {
            scratch.assign(lua_type(lua, -1) == LUA_TSTRING ? string_arg(lua, -1) : "non-string command error");
            lua_settop(lua, base); throw std::runtime_error(scratch);
        }
        lua_settop(lua, base); return pumped;
    }
    static int include(lua_State* state) {
        auto& self = engine(state);
        if (lua_type(state, 2) != LUA_TSTRING) {
            self.record("invalid_argument", "", "include expects a resource path string");
            self.write_direct_lua_log(state, 1,
                u8"include\u306e\u5f15\u6570\u304c\u4e0d\u6b63\u3067\u3059"); return 0;
        }
        const auto base = self.frames.size();
        bool missing = false;
        if (!self.prepare_include(c_string_prefix(string_arg(state, 2)), &missing)) {
            if (missing) self.write_direct_lua_log(state, 1,
                u8"include\u3067\u5bfe\u8c61\u306e\u30d5\u30a1\u30a4\u30eb\u304c\u898b\u3064\u304b\u308a\u307e\u305b\u3093");
            return 0;
        }
        // Owned frames live in Impl; only trivial locals cross protected Lua calls.
        int status = luaL_loadbuffer(state, self.frames.back().bytes.data(),
            self.frames.back().bytes.size(), self.frames.back().chunk_name.c_str());
        const bool compiled = status == 0;
        if (compiled) status = lua_pcall(state, 0, 0, 0);
        if (status != 0) self.failed_path = self.frames[base].path;
        self.frames.resize(base);
        if (status != 0) {
            std::size_t size = 0;
            const char* value = lua_type(state, -1) == LUA_TSTRING ? lua_tolstring(state, -1, &size) : nullptr;
            self.record(compiled ? "lua_runtime_error" : "lua_compile_error", self.failed_path,
                value ? std::string_view(value, size) : std::string_view("non-string Lua error"), nullptr,
                ScriptDiagnosticOrigin::include_resource);
            lua_pop(state, 1);
        }
        return 0;
    }
    static std::string_view encoding_field(lua_State* state, const char* name) {
        lua_pushstring(state, name);
        lua_rawget(state, 2);
        const auto value = lua_type(state, -1) == LUA_TSTRING ? string_arg(state, -1) : std::string_view{};
        lua_pop(state, 1);
        return value;
    }
    static bool supported_encoding(std::string_view name) noexcept {
        return name == "sjis" || name == "euc" || name == "jis" || name == "utf8";
    }
    static int convert(lua_State* state) {
        auto& self = engine(state);
        if (lua_type(state, 2) != LUA_TTABLE) {
            self.write_direct_lua_log(state, 1, "convertEncoding: invalid arguments");
            return empty_host_object(state);
        }
        const auto to = encoding_field(state, "to");
        if (!supported_encoding(to)) {
            self.write_direct_lua_log(state, 1, "convertEncoding: invalid destination");
            return empty_host_object(state);
        }
        const auto from = encoding_field(state, "from");
        const auto source = encoding_field(state, "source");
        if (!supported_encoding(from) && !source.empty())
            throw std::runtime_error("convertEncoding automatic source detection is unsupported");
        self.return_frames.push_back(convert_encoding(supported_encoding(from) ? from : to, to, source));
        return push_owned_return(state);
    }
    static int info(lua_State* state) {
        auto& self = context(state);
        lua_newtable(state);
        text(state, "name", "Selenis"); text(state, "version", version);
        text(state, "kind", "independent_compatibility_core");
        boolean(state, "native_engine_required", false);
        boolean(state, "complete_sdk", false); boolean(state, "fully_reconstructed", false);
        boolean(state, "headless", true);
        boolean(state, "exec_menu_pending", self.exec_menu_transition.has_value());
        if (self.exec_menu_transition) number(state, "exec_menu_previous_status", self.exec_menu_transition->previous_status);
        if (self.exec_menu_requested_at) number(state, "exec_menu_requested_at", *self.exec_menu_requested_at);
        number(state, "implemented_host_method_subsets", self.slot_options ? 46 : 44);
        boolean(state, "stable_body_joint_memory_slots", bool(self.slot_options));
        boolean(state, "owned_named_story_slots", bool(self.story_slot_store));
        boolean(state, "native_story_wire_interoperability", false);
        boolean(state, "natural_sound_finish_owned_event_subset", true);
        boolean(state, "full_native_sound_finish_phase", false);
        boolean(state, "http_response_and_explicit_lua_request", true);
        boolean(state, "http_network_listener", false);
        number(state, "diagnostic_only_host_methods", 7);
        boolean(state, "platform_service_backends", false);
        number(state, "debug_skip_target", self.debug_skip_target);
        boolean(state, "debug_skip_target_and_wait_subset", true);
        boolean(state, "debug_skip_completion_reconstruction", true);
        boolean(state, "key_override_subset", true);
        boolean(state, "cpp_touch_ingress_and_gesture_subset", true);
        boolean(state, "automatic_input_frame_loop", false);
        boolean(state, "native_input_producer_and_platform_parity", false);
        boolean(state, "owned_key_event_registries_and_explicit_dispatch", true);
        boolean(state, "native_complete_key_event_polling_gates", false);
        boolean(state, "tag_command_pipeline", true);
        boolean(state, "ordinary_nonhoming_wait_glyph", true);
        boolean(state, "ordinary_homing_wait_glyph", true);
        boolean(state, "logical_message_metrics_and_rt", true);
        boolean(state, "ordinary_raw2_and_automatic_extent", true);
        boolean(state, "ordinary_numeric_trans_type1_cpu", true);
        boolean(state, "full_native_glyph_and_transition_parity", false);
        boolean(state, "calllua_command_subset", true);
        boolean(state, "variable_os_query_subset", true);
        text(state, "reference_command_profile", self.reference_commands.profile == ReferenceCommandProfile::none
             ? "none" : "android-arm64-rev3294");
        number(state, "reference_caption_no_effect_dispatches", self.reference_commands.caption_no_effect_dispatches);
        boolean(state, "caption_title_backend", false);
        boolean(state, "skip_command_state_and_input_two_wait_subset", true);
        boolean(state, "automode_scalar_configuration_and_touch_hold_subset", true);
        boolean(state, "automode_syncse_current_named_se_subset", true);
        boolean(state, "ordered_script_wait_and_display_confirmation_subset", true);
        boolean(state, "ordinary_captured_history_query_subset", true);
        boolean(state, "registered_script_anchor_checkpoint_subset", true);
        boolean(state, "automode_allowed", self.automode.allow);
        boolean(state, "automode_active", self.automode.active);
        boolean(state, "native_automode_events_icons_sync_and_text_timer", false);
        boolean(state, "event_running_program_jump_and_call_subset", true);
        boolean(state, "event_owned_wait_jump_and_call_subset", true);
        boolean(state, "skip_allowed", self.skip.allow);
        boolean(state, "skip_unread", self.skip.unread);
        boolean(state, "skip_command_active", self.skip.command_skip);
        boolean(state, "skip_control_active", self.skip.control_skip);
        boolean(state, "native_skip_key_read_tracking_and_events", false);
        boolean(state, "cpp_same_runtime_script_and_pcm_checkpoint", true);
        boolean(state, "cpp_scene_checkpoint", true);
        number(state, "slider_callback_hooks", self.slider_callbacks.size());
        number(state, "active_slider_callback_frames", self.slider_callback_frames.size());
        number(state, "calllua_calls", self.lua_call_count);
        number(state, "calllua_failures", self.lua_call_failures);
        number(state, "active_calllua_frames", self.lua_call_frames.size());
        boolean(state, "integer_constant_expressions", true);
        boolean(state, "expression_variable_store", true);
        boolean(state, "ascii_string_expressions", true);
        boolean(state, "native_variable_assignment_subset", true);
        boolean(state, "native_variable_system_subsets", true);
        boolean(state, "native_variable_resource_existence_subset", true);
        boolean(state, "computed_variable_names", true);
        boolean(state, "bounded_repeated_dollar_expressions", true);
        number(state, "dollar_pass_limit", CommandQueue::maximum_dollar_passes);
        boolean(state, "synthetic_script_step_and_timed_waits", true);
        boolean(state, "ordinary_nonloop_se_pcm_and_captured_sound_wait", true);
        boolean(state, "se_loop_pcm", true);
        boolean(state, "immediate_se_stop", true);
        boolean(state, "immediate_se_gain_pan", true);
        boolean(state, "timed_se_fades_with_explicit_owner_tick", true);
        number(state, "pending_audio_fades", self.audio.fades()->pending() + self.audio.pending_play_fades());
        boolean(state, "automatic_audio_fade_clock", false);
        boolean(state, "lazy_script_queries_jump_call_and_loading_lua", true);
        text(state, "asb_identifier_policy", self.asb_identifier_policy == IdentifierPolicy::bounded_bytes
             ? "bounded-bytes" : "strict-utf8");
        boolean(state, "asb_opaque_identifiers", self.asb_identifier_policy == IdentifierPolicy::bounded_bytes);
        boolean(state, "identifier_encoding_detection_or_transcoding", false);
        boolean(state, "full_native_parser_and_nested_loading", false);
        boolean(state, "audio_device_output", false);
        boolean(state, "audio_fades_voice_and_video", false);
        boolean(state, "audio_loops_gain_pan_fades_voice_and_video", false);
        number(state, "variable_count", self.variables.size());
        number(state, "variable_scope_depth", self.variables.scope_depth());
        boolean(state, "cpp_variable_state_envelope", true);
        boolean(state, "engine_state_serialization", false);
        number(state, "script_call_depth", self.script.call_depth());
        number(state, "macro_file_count", self.macros.files().size());
        number(state, "autosave_mode", self.autosave.mode());
        boolean(state, "autosave_configuration_and_explicit_save_intent", true);
        boolean(state, "native_save_lifecycle_and_serialization", false);
        boolean(state, "owned_global_system_persistence", bool(self.variable_persistence));
        boolean(state, "global_variables_dirty", self.variables.global_dirty());
        boolean(state, "resource_file_copy_delete", bool(self.lua_io_store));
        boolean(state, "resource_file_cache_clear", true);
        boolean(state, "owned_stop_entry_and_reason_consumers", true);
        boolean(state, "story_save_intent_provider", bool(self.story_save));
        boolean(state, "owned_text_layer_commands", true);
        boolean(state, "native_font_layout_backend", false);
        boolean(state, "owned_plain_font_state_and_continuous_layout", true);
        boolean(state, "continuous_text_layout_configured", self.text_layers.continuous_layout_enabled());
#ifdef SELENIS_FREETYPE
        boolean(state, "resource_freetype_backend_compiled", true);
#else
        boolean(state, "resource_freetype_backend_compiled", false);
#endif
        number(state, "owned_backlog_pages", self.backlog.size());
        boolean(state, "owned_backlog_write_enabled", self.backlog.write_enabled());
        boolean(state, "owned_backlog_menu_allowed", self.backlog.menu_allowed());
        number(state, "reference_mouse_autohide", self.mouse_command.autohide);
        boolean(state, "native_hide_allowed", self.hide_allowed);
        boolean(state, "native_rclick_allowed", self.rclick_allowed);
        number(state, "macro_calls", self.macro_calls);
        boolean(state, "macro_file_calls_and_string_local_arguments", true);
        boolean(state, "inline_structural_macros", false);
        number(state, "active_string_return_frames", self.return_frames.size());
        number(state, "string_return_depth", self.return_depth);
        number(state, "active_script_query_returns", self.script_query_frames.size());
        number(state, "active_script_stack_returns", self.script_stack_return_frames.size());
        number(state, "active_script_stack_return_bytes", self.script_stack_return_bytes);
        number(state, "active_png_comment_returns", self.png_comment_frames.size());
        number(state, "active_png_comment_return_bytes", self.png_comment_return_bytes);
        number(state, "active_wait_reason_returns", self.wait_reason_frames.size());
        boolean(state, "owned_script_position_inspection_and_update_subset", true);
        boolean(state, "event_filters_and_explicit_callbacks", true);
        boolean(state, "native_event_status_scheduler", false);
        boolean(state, "save_load_input_event_producers", false);
        boolean(state, "explicit_file_notifications", true);
        boolean(state, "project_input_notification", true);
        number(state, "event_callback_slots", self.event_handlers.size());
        number(state, "pending_events", self.events.size());
        boolean(state, "debug_and_host_log_pipeline", true);
        number(state, "debug_command_mode", self.debug_command.mode);
        number(state, "debug_command_level", self.debug_command.level);
        boolean(state, "debug_command_actual_log_policy_subset", true);
        boolean(state, "debug_server_socket", false);
        number(state, "retained_log_count", self.log_buffer.entries().size());
        number(state, "dropped_log_count", self.log_buffer.dropped());
        boolean(state, "official_log_options_encoding_and_device_output_parity", false);
        boolean(state, "native_command_catalog_and_script_scheduler", false);
        number(state, "pending_commands", static_cast<double>(self.commands.size()));
        boolean(state, "resource_magic_paths", true);
        boolean(state, "official_magic_path_global_state_and_error_parity", false);
        text(state, "magic_path_state", "per Runtime");
        boolean(state, "png_plain_text_comments", true);
        boolean(state, "png_compressed_text_comments", false);
        boolean(state, "png_pixel_decoding", false);
        boolean(state, "cpp_png_pixel_decoding", true);
        boolean(state, "cpp_cpu_surface_cache", true);
        boolean(state, "cpp_candidate_image_layer_loading", true);
        boolean(state, "cpp_numeric_layer_tree_and_subtree_replacement", true);
        boolean(state, "jpeg_image_backend_compiled", jpeg_image_available());
        boolean(state, "surface_cache_image_candidates", true);
        boolean(state, "ordinary_layers_share_surface_images", true);
        boolean(state, "full_native_layer_creation", false);
        boolean(state, "cpp_scene_tree", true);
        boolean(state, "owned_anime_image_sequence_consumer", true);
        number(state, "owned_anime_objects", self.anime.size());
        boolean(state, "layer_shader_registry_and_draw_bindings", true);
        boolean(state, "layer_shader_compiler_available", self.layer_shader_compiler_available);
        boolean(state, "hlsl_compiler_available", hlsl_compiler_available());
        number(state, "registered_layer_shader_programs", self.layer_shaders.size());
        boolean(state, "full_native_anime_and_shader_parity", false);
        boolean(state, "modal_dialog_provider_available", static_cast<bool>(self.dialog_modal));
        boolean(state, "owned_modal_dialog_wait_and_token_resume", true);
        boolean(state, "owned_modal_dialog_pending", self.script.dialog_active());
        boolean(state, "native_dialog_result_text_input_and_device_ui", false);
        boolean(state, "owned_dialog_result_and_utf8_text_writeback", true);
        boolean(state, "video_decoder_backend_available", video_ffmpeg_available());
        boolean(state, "resource_video_enabled", static_cast<bool>(self.video));
        boolean(state, "scene_raster_cache_enabled", static_cast<bool>(self.current_raster_cache));
        boolean(state, "owned_fullscreen_and_layer_video", static_cast<bool>(self.video));
        boolean(state, "native_video_device_and_format_parity", false);
        boolean(state, "cpp_cpu_rendering", true);
        boolean(state, "lua_surface_methods", true);
        number(state, "lua_surface_method_subsets", 5);
        boolean(state, "surface_automatic_publication", false);
        boolean(state, "font_cache_restore", true);
        boolean(state, "cpp_font_atlas_lookup_and_scene_consumer", true);
        boolean(state, "native_font_selection_rasterization_and_layout", false);
        boolean(state, "gpu_texture_upload", false);
        boolean(state, "official_png_comment_error_parity", false);
        text(state, "png_comment_backend", "LodePNG");
        boolean(state, "instance_random_generator", true);
        boolean(state, "official_random_seed_and_state_parity", false);
        text(state, "random_generator", "std::mt19937");
        text(state, "random_seed_policy", "project fixed default or explicit C++ RuntimeOptions");
        number(state, "random_minimum", 0); number(state, "random_maximum", RandomGenerator::maximum);
#if SELENIS_HAS_SERICA
        std::size_t method_count = 0;
        if (self.rebuild_options.enable_psb_emote) {
            const auto& emote_methods = require_serica_api().methods();
            method_count = std::count_if(emote_methods.begin(), emote_methods.end(), [&self](const serica::EmoteMethodInfo& info) {
                return require_serica_api().supports(info.lua_name, self.rebuild_options.psb_frame_renderer.get());
            });
        }
        number(state, "implemented_emote_methods", method_count);
#else
        number(state, "implemented_emote_methods", 0);
#endif
        boolean(state, "emote_backend_available", self.rebuild_options.enable_psb_emote);
        boolean(state, "owned_automode_exit_registry_and_transition_consumer", true);
        boolean(state, "automode_exit_event_registered", self.mode_events.inspect(ModeEventSlot::automode_out).has_value());
        boolean(state, "owned_automode_and_commandskip_in_out_consumers", true);
        boolean(state, "owned_controlskip_in_out_consumers", true);
        boolean(state, "bounded_script_frame_input_phases", true);
        boolean(state, "shared_owner_frame_media_stage_audio_callback_phases", true);
        boolean(state, "explicit_bounded_frame_pcm_simulation", true);
        boolean(state, "owned_sound_finish_event_snapshots", true);
        boolean(state, "owned_hide_transition_dialog_event_recovery", true);
        boolean(state, "owned_handler_event_call_frames", true);
        boolean(state, "owned_scene_layer_input_producer", true);
        boolean(state, "owned_six_slot_layer_event_registry", true);
        boolean(state, "ordinary_lyprop_ignored_creation_fields", true);
        boolean(state, "ordinary_layer_current_next_publication", self.buffered_layers());
        boolean(state, "ordinary_layer_publication_pending", self.layer_publication_pending);
        boolean(state, "full_native_flip_verified", false);
        boolean(state, "owned_layer_position_anchor_positive_scale_degree_rotation", true);
        boolean(state, "layer_transform_shared_by_pixels_hit_and_drag", true);
        boolean(state, "full_native_layer_property_parity", false);
        boolean(state, "raw_surface_alpha_layer_hit_subset", true);
        boolean(state, "logical_position_layer_drag_subset", true);
        boolean(state, "owned_full_block_deferred_layer_events", true);
        boolean(state, "project_hide_temporary_draggable_restore", true);
        boolean(state, "native_touch_key_queue_and_coordinate_producer", false);
        boolean(state, "owned_core_key_input_queue", true);
        boolean(state, "exact_functional_host_binding_counts", true);
        boolean(state, "explicit_id_ordinary_layer_information", true);
        boolean(state, "owned_avoid_configuration_and_role_frame_overlay_pcm_gate", true);
        boolean(state, "full_native_layer_hit_drag_parity", false);
        boolean(state, "project_message_hide_provider", self.project_message_hide);
        boolean(state, "project_message_hidden", self.project_message_hidden);
        boolean(state, "native_deferred_layer_events", false);
        boolean(state, "native_complete_execute_phase", false);
        boolean(state, "host_supplied_input_snapshot", true);
        boolean(state, "device_input_backend", false);
        boolean(state, "automatic_frame_loop", false);
        boolean(state, "read_only_resources", !self.lua_io_store);
        boolean(state, "original_resource_mounts_readonly", true);
        boolean(state, "explicit_logical_screen_dimensions", bool(self.screen_dimensions));
        boolean(state, "explicit_readonly_lua_io", bool(self.resource_io));
        boolean(state, "isolated_lua_io_store", bool(self.lua_io_store));
        boolean(state, "isolated_lua_io_directory_store", self.lua_io_store && self.lua_io_store->directory_backed());
        boolean(state, "explicit_lua_system_services", bool(self.system_services));
        boolean(state, "explicit_lua_pluto", bool(self.pluto));
        boolean(state, "native_pluto_save_format", false);
        boolean(state, "wave_pcm8_16_24_32_float32_to_owned_pcm16", true);
        boolean(state, "audio_resampling", true);
        boolean(state, "lua_io_host_filesystem_and_save_writes", false);
        boolean(state, "bounded_asb_reader", true);
        boolean(state, "asb_load_time_lua_subset", true);
        boolean(state, "iet_load_time_lua_subset", true);
        boolean(state, "bounded_utf8_iet_reader", true);
        boolean(state, "owned_script_jump_call_return_subset", true);
        boolean(state, "limited_pack_resources", true);
        boolean(state, "indexed_file_pack_resources", true);
        boolean(state, "full_pack_compatibility", false);
        boolean(state, "explicit_text_encoding", true);
        boolean(state, "automatic_encoding_detection", false);
        boolean(state, "official_babel_mapping_and_error_parity", false);
        text(state, "text_encoding_backend", "platform iconv");
        lua_newtable(state);
        for (const char* name : {"sjis", "euc", "jis", "utf8"}) boolean(state, name, true);
        lua_setfield(state, -2, "text_encodings");
        text(state, "pack_resource_names", "ASCII subset");
        lua_newtable(state);
        boolean(state, "pf6", true); boolean(state, "pf8", true);
        lua_setfield(state, -2, "pack_formats");
        number(state, "include_depth_limit", maximum_include_depth);
        number(state, "diagnostic_count", context(state).diagnostics.size());
        number(state, "dropped_diagnostics", context(state).dropped);
        lua_newtable(state);
        number(state, "revision", reference_revision);
        text(state, "platform", "Android ARM64"); text(state, "binary_sha256", reference_sha256);
        text(state, "verification", "static_reference_only");
        number(state, "host_methods", reference_count("engine"));
        number(state, "emote_player_methods", reference_count("emote"));
        lua_setfield(state, -2, "reference"); return 1;
    }
    static int method_info(lua_State* state) {
        const auto space = string_arg(state, 1);
        const auto name = string_arg(state, 2);
        if (space != "engine" && space != "emote") return luaL_error(state, "unknown reference namespace");
        const auto* row = find_reference(space, name);
        const bool slot_method=space=="engine" && (name=="saveToMemory" || name=="loadFromMemory");
        const bool model_host_method = space == "engine"
            && (name == "createEmoteLayer" || name == "getEmoteLayer" || name == "getEmoteVersion");
#if SELENIS_HAS_SERICA
        const auto& options = context(state).rebuild_options;
        const bool model_method = options.enable_psb_emote
            && ((space == "emote" && require_serica_api().supports(name, options.psb_frame_renderer.get()))
                || model_host_method);
#else
        constexpr bool model_method = false;
#endif
        const bool absent_model_diagnostic = !context(state).serica_present && model_host_method;
        const bool implemented = model_method || implements_subset(space, name) || (slot_method && bool(context(state).slot_options));
        lua_newtable(state);
        boolean(state, "reference_registered", row != nullptr);
        boolean(state, "implemented_subset", implemented);
        const bool diagnostic = absent_model_diagnostic || (space == "engine"
            && (name == "writeClipboard" || name == "setUseGlobalCapture"
                || name == "callShellExecute" || name == "getWindowHandle" || name == "callOeAPI"
                || name == "initNis" || name == "dumpMemoryStatus"));
        boolean(state, "diagnostic_only", diagnostic);
        boolean(state, "callable", implemented || diagnostic);
        boolean(state, "complete_behavior_verified", false);
        text(state, "verification", implemented ? "local_synthetic_contracts_only"
            : absent_model_diagnostic ? "optional_backend_unavailable"
            : diagnostic ? "reference_android_diagnostic_only" : "not_implemented");
        if (diagnostic) text(state, "functional_backend", "unsupported");
        if (row) {
            text(state, "cpp_signature", row->cpp_signature);
            text(state, "function_address", row->address);
            text(state, "reference_verification", "static_registration_only");
        }
        return 1;
    }
    static int tag_number(lua_State* state) {
        if (lua_type(state, 1) != LUA_TNUMBER) return luaL_error(state, "expected a numeric tag value");
        auto& self = context(state);
        self.return_frames.push_back(normalize_tag_number(lua_tonumber(state, 1)));
        return push_owned_return(state);
    }
    static int layer_color(lua_State* state) {
        lua_pushnumber(state, parse_layer_color(string_arg(state, 1))); return 1;
    }
#include "runtime_slots_impl.inc"
    void require_normal_initialization_boundary() const {
        require_input_owner();
        if (!runtime_owner || runtime_owner->slot_retiring_ || slot_busy || slot_reconstruction || restore_preparing || retired
            || reading_script_resource || loading_asb_program || pending_script_load
            || audio_loading || editing_layer_state || consuming_sound_completions
            || consuming_video_completions || pumping_events || deferred_layer_events.replaying()
            || draining_layer_continuations || layer_tween_sequence || layer_timeline.has_staged_update()
            || !callback_frames.empty() || !lua_call_frames.empty() || !slider_callback_frames.empty()
            || !event_frames.empty() || !log_frames.empty() || !frames.empty()
            || !return_frames.empty() || return_depth || !script_query_frames.empty()
            || !script_stack_return_frames.empty() || !png_comment_frames.empty()
            || !wait_reason_frames.empty() || command_frames.size() > 1 || pending_wait)
            throw std::logic_error("normal initialization requires an ordinary serial owner boundary");
        if (startup_boot_program.empty())
            throw std::logic_error("normal initialization requires an explicitly configured Boot program");
        if (scene_transition || script.dialog_active() || modal_dialog.pending() || fullscreen_video
            || script.fullscreen_video_active())
            throw std::logic_error("normal initialization cannot replace a live modal/transition producer");
    }
    std::size_t normal_initialization_retained_bytes(std::size_t maximum) const {
        SlotPreparationCredit credit{maximum};
        credit.charge(sizeof(Impl));
        credit.charge(slot_retained_bytes(maximum));
        credit.charge(variables.byte_count()); credit.charge(read_tracking.byte_count());
        credit.charge(commands.byte_count()); credit.charge(script.registry_byte_count());
        credit.charge(backlog.byte_count());
        credit.charge(layers.metadata_bytes()); credit.charge(current_layers.metadata_bytes());
        credit.charge(layer_shaders.source_bytes()); credit.charge(anime.metadata_bytes());
        credit.charge(mode_events.byte_count());
        const auto file_bytes = resources->cache_stats().extent_bytes;
        if (file_bytes > credit.available())
            throw std::length_error("normal initialization retained resource extent exceeds its preparation credit");
        credit.charge(static_cast<std::size_t>(file_bytes));
        if (video) {
            const auto state = video->stats();
            credit.charge(state.image_bytes); credit.charge(state.pcm_bytes);
        }
        // The initialized live VM is retained once. A private candidate's small
        // unused VM is separately charged until publication closes it.
        if (lua && owns_lua) {
            credit.charge(static_cast<std::size_t>(lua_gc(lua, LUA_GCCOUNT, 0)) * 1024);
            credit.charge(static_cast<std::size_t>(lua_gc(lua, LUA_GCCOUNTB, 0)));
        }
        return credit.charged;
    }

    void register_api() {
#if SELENIS_HAS_SERICA
        if (rebuild_options.enable_psb_emote) lua_context->emote_players.install(lua, true);
#endif
        luaL_newmetatable(lua, engine_type);
        lua_newtable(lua);
        host_function<1, now>("now"); host_function<1, mouse>("getMousePoint");
        host_function<1, touches>("getTouchPoint"); host_function<1, touch_count>("getTouchCount");
        host_function<1, frame_number>("getFrameNumber");
        host_function<2, log_boundary<key<KeyQuery::push>, 1>>("isPush");
        host_function<2, log_boundary<key<KeyQuery::down>, 1>>("isDown");
        host_function<2, log_boundary<key<KeyQuery::down_edge>, 1>>("isDownEdge");
        host_function<2, log_boundary<key<KeyQuery::up_edge>, 1>>("isUpEdge");
        host_function<2, log_boundary<key<KeyQuery::decide>, 1>>("isDecide");
        host_function<2, log_boundary<override_key>>("overrideKey");
        host_function<2, log_boundary<touch_number_setting<false>>>("setUseMultiTouch");
        host_function<2, log_boundary<touch_number_setting<true>>>("setFlickSensitivity");
        host_function<2, log_boundary<touch_hold_setting>>("setUseTouchHold");
        host_function<2, log_boundary<set_http_response>>("setHttpResponse");
        function("writeClipboard", safe<log_boundary<platform_diagnostic<0>>>);
        function("setUseGlobalCapture", safe<log_boundary<platform_diagnostic<1>>>);
        function("callShellExecute", safe<log_boundary<platform_diagnostic<2>, 1>>);
        function("getWindowHandle", safe<log_boundary<platform_diagnostic<3>, 1>>);
        function("callOeAPI", safe<log_boundary<platform_diagnostic<4>>>);
        function("initNis", safe<log_boundary<platform_diagnostic<5>, 1>>);
        function("dumpMemoryStatus", safe<log_boundary<platform_diagnostic<6>, 1>>);
        host_function<2, log_boundary<return_boundary<0>, 1>>("file");
        host_function<2, log_boundary<exists, 1>>("isFileExists");
        host_function<2, log_boundary<include>>("include");
        host_function<2, return_boundary<3>>("convertEncoding");
        host_function<1, random>("random");
        if (slot_options) {
            host_function<1, save_memory_method>("saveToMemory");
            host_function<2, load_memory_method>("loadFromMemory");
        }
        host_function<2, log_boundary<png_text, 1>>("loadPngComments");
        host_function<2, log_boundary<bind_surface<false>>>("bindSurface");
        host_function<2, log_boundary<bind_surface<true>>>("bindSurfaceAsync");
        host_function<2, log_boundary<unbind_surface>>("unbindSurface");
        host_function<1, clear_surface_queue>("clearSurfaceLoadQueue");
        host_function<2, loading_surface>("isLoadingSurface");
        host_function<2, log_boundary<restore_font_cache>>("restoreFontCache");
        host_function<2, log_boundary<magic_path>>("setMagicPath");
#if SELENIS_HAS_SERICA
        if (rebuild_options.enable_psb_emote) {
            host_function<2, log_boundary<create_emote_layer, 1>>("createEmoteLayer");
            host_function<2, log_boundary<get_emote_layer, 1>>("getEmoteLayer");
            host_function<1, emote_version>("getEmoteVersion");
        }
#endif
        if (!serica_present) {
            host_function<2, unavailable_create_emote_layer>("createEmoteLayer");
            host_function<2, empty_host_object>("getEmoteLayer");
            host_function<1, unavailable_emote_version>("getEmoteVersion");
        }
        host_function<2, command_boundary<direct_tag>>("tag");
        host_function<2, command_boundary<queued_tag>>("enqueueTag");
        host_function<2, log_boundary<set_tag_filter>>("setTagFilter");
        host_function<2, log_boundary<debug_log>>("debug");
        host_function<2, log_boundary<set_log_filter>>("setLogFilter");
        host_function<2, log_boundary<return_boundary<1>, 1>>("var");
        host_function<2, log_boundary<set_event_filter>>("setEventFilter");
        host_function<2, log_boundary<set_event_handler>>("setEventHandler");
        host_function<1, get_script_status>("getScriptStatus");
        host_function<2, log_boundary<set_script_status>>("setScriptStatus");
        host_function<2, set_debug_skip>("debugSkip");
        host_function<1, get_script_wait_reason>("getScriptWaitReason");
        host_function<2, log_boundary<script_query_boundary<get_script_block>, 1>>("getScriptBlock");
        host_function<2, log_boundary<script_query_boundary<get_script_size>, 1>>("getScriptSize");
        host_function<1, get_script_stack>("getScriptStack");
        host_function<2, set_script_stack>("setScriptStack");
        lua_setfield(lua, -2, "__index"); text(lua, "__metatable", "protected engine");
        lua_pop(lua, 1);
        auto** pointer = static_cast<LuaContext**>(lua_newuserdata(lua, sizeof(LuaContext*)));
        *pointer = lua_context.get(); luaL_getmetatable(lua, engine_type); lua_setmetatable(lua, -2);
        lua_pushvalue(lua, -1); engine_reference = luaL_ref(lua, LUA_REGISTRYINDEX);
        lua_setglobal(lua, "engine");
        lua_newtable(lua);
        function("info", safe<info>); function("methodInfo", safe<method_info>);
        function("normalizeTagNumber", safe<return_boundary<4>>); function("parseLayerColor", safe<layer_color>);
        function("registerCommand", safe<lua_register_command>);
        function("pumpCommands", safe<command_boundary<lua_pump>>);
        function("setVariable", safe<set_variable>); function("peekVariable", safe<return_boundary<2>>);
        function("setSliderCallback", safe<set_slider_callback>);
        function("pushVariableScope", safe<push_variable_scope>);
        function("popVariableScope", safe<pop_variable_scope>);
        function("dispatchEvent", safe<event_boundary<direct_event>>);
        function("notifyFrame", safe<event_boundary<enter_frame>>);
        function("setClickWaiting", safe<event_boundary<set_click_wait>>);
        function("notifyDebugSkipOut", safe<event_boundary<debug_skip_out>>);
        function("notifyBeforeSave", safe<event_boundary<file_notification<4>>>);
        function("notifyAfterLoad", safe<event_boundary<file_notification<5>>>);
        function("notifyInputEvent", safe<event_boundary<input_notification>>);
        lua_setglobal(lua, "selenis");
        // Reuse closures: creating one can run a failing Lua GC finalizer before pcall.
        return_trampolines[0] = trampoline(safe<file>);
        return_trampolines[1] = trampoline(safe<expression_value>);
        return_trampolines[2] = trampoline(safe<peek_variable>);
        return_trampolines[3] = trampoline(safe<convert>);
        return_trampolines[4] = trampoline(safe<tag_number>);
        host_log_trampoline = trampoline(safe<host_log_operation>);
        log_filter_trampoline = trampoline(safe<log_filter_operation>);
        tag_filter_trampoline = trampoline(safe<filter_operation>);
        dispatch_trampoline = trampoline(safe<external_tag>);
        pump_trampoline = trampoline(safe<pump_operation>);
        script_trampoline = trampoline(safe<script_operation>);
        script_query_trampoline = trampoline(safe<script_query_result>);
        script_stack_return_trampoline = trampoline(safe<script_stack_result>);
        png_comment_trampoline = trampoline(safe<png_comment_result>);
        wait_reason_trampoline = trampoline(safe<wait_reason_result>);
        event_filter_trampoline = trampoline(safe<event_filter_operation>);
        handler_trampoline = trampoline(safe<handler_operation>);
        slider_callback_trampoline = trampoline(safe<slider_callback_operation>);
        notification_trampolines[0] = trampoline(safe<external_notification<4>>);
        notification_trampolines[1] = trampoline(safe<external_notification<5>>);
        notification_trampolines[2] = trampoline(safe<external_notification<6>>);
        lua_call_trampoline = trampoline(safe<lua_call_operation>);
        event_dispatch_trampoline = trampoline(safe<event_operation>);
        event_pump_trampoline = trampoline(safe<event_pump_operation>);
        frame_trampoline = trampoline(safe<enter_frame>);
        deferred_replay_trampoline = trampoline(safe<replay_deferred_operation>);
        wait_trampoline = trampoline(safe<host_click_wait>);
        skip_trampoline = trampoline(safe<debug_skip_out>);
    }
};
void Runtime::Impl::accept_bows_transition() {
    bows_transition_rollback->accept();
    bows_transition_rollback.reset();
    bows_transition_completed = false;
}
bool Runtime::Impl::rollback_bows_transition() noexcept {
    auto rollback = std::move(bows_transition_rollback);
    if (!rollback) return false;
    rollback->rollback();
    bows_transition_completed = false;
    bows_failure_restored = true;
    return true;
}
bool Runtime::rollback_failed_load_frame() noexcept {
    if (impl_->surface_owner != std::this_thread::get_id()) return false;
    impl_->rollback_bows_transition();
    return std::exchange(impl_->bows_failure_restored, false);
}
bool Runtime::take_exit_request() {
    impl_->require_input_owner();
    return !impl_->bows_transition_rollback && std::exchange(impl_->exit_requested, false);
}
void Runtime::acknowledge_load_frame() {
    impl_->require_input_owner();
    if (impl_->bows_transition_completed) impl_->accept_bows_transition();
}
Runtime::Runtime(std::shared_ptr<Host> host, std::shared_ptr<const Resources> resources, RuntimeOptions options) {
    std::optional<SystemConfigurationReadResult> startup;
    std::size_t idle_file_bytes = 0;
    if (options.system_configuration) {
        if (!host) throw std::invalid_argument("a host is required");
        if (!resources) resources = std::make_shared<MemoryResources>();
        // Startup INI is read from the explicit readonly mounts. Store overlays
        // remain ordinary Runtime resources; they cannot select system.ini.
        startup = read_system_configuration(*resources, *options.system_configuration);
        const auto& config = startup->configuration;
        options.script_charset = config.script_charset;
        options.enable_native_iet_frontend = true;
        if (config.boot.empty())
            throw std::invalid_argument("startup BOOT must select a nonempty mounted script");
        if (config.width < 0 || config.height < 0 || ((config.width == 0) != (config.height == 0)))
            throw std::invalid_argument("startup dimensions require two positive values or two native-default zeros");
        if ((config.side_cut && !options.stage_side_cut_supported)
            || !config.side_picture.empty() || config.power_saving != 0 || config.no_save)
            throw std::logic_error("startup side presentation, power saving and NO_SAVE require unsupported host consumers");
        if (config.surface_cache_size < 0 || config.font_cache_size <= 0)
            throw std::invalid_argument("startup cache budgets require nonnegative Surface and positive Font capacity");
        if ((config.debug_mode != 0 && config.debug_mode != 1) || config.debug_level < 0 || config.debug_level > 3)
            throw std::invalid_argument("startup debug supports mode 0/1 and levels 0..3");
        // Explicit Bridge embedding policy. These bounded owners have different
        // structures from the reference caches; no native budget equivalence is
        // claimed. INI capacities only reduce the embedding's existing caps.
        const auto cache_field = startup->document.find_string(startup->selected_section, "SURFACE_CACHE_SIZE");
        if (!cache_field || cache_field->empty()) {
            // Preserve the configured native alias threshold. When the package
            // gives no cache limit, the embedding budget can back immutable
            // file pixels after their names are retired by the alias manager.
            idle_file_bytes = std::min(options.surface_limits.max_idle_pixel_bytes,
                                       options.surface_limits.max_pixel_bytes);
        }
        options.surface_limits.max_idle_pixel_bytes = std::min(
            options.surface_limits.max_idle_pixel_bytes, static_cast<std::size_t>(config.surface_cache_size));
        options.font_cache_limits.max_rgba_bytes = std::min(
            options.font_cache_limits.max_rgba_bytes, static_cast<std::size_t>(config.font_cache_size));
        options.resource_font_limits.max_cached_rgba_bytes = std::min(
            options.resource_font_limits.max_cached_rgba_bytes, static_cast<std::size_t>(config.font_cache_size));
        if (config.width != 0) options.screen_dimensions = ScreenDimensions{config.width, config.height};
        options.logging.enabled = config.debug_mode != 0;
        options.logging.maximum_level = config.debug_level;
    }
    if (options.enable_native_iet_frontend && !options.iet_tag_configuration) {
        if (!resources) resources = std::make_shared<MemoryResources>();
        // Mounted tag.ini is a UTF8 provider key; its bytes use the selected
        // parser charset. The writable overlay cannot select this registry.
        if (auto tag_bytes = read_resource_file(*resources, "tag.ini")) {
            IniDocument tag_ini(options.script_charset);
            tag_ini.parse(*tag_bytes);
            options.iet_tag_configuration = std::move(tag_ini);
        }
    }
    // This retains the existing persistence/platform initialization stages.
    impl_ = std::make_unique<Impl>(std::move(host), std::move(resources), std::move(options), false, idle_file_bytes);
    impl_->runtime_owner=this;
    if (impl_->slot_options && !impl_->slot_options->bootstrap_lua.empty()) impl_->run_slot_bootstrap();
    if (!startup) return;
    const auto& config = startup->configuration;
    impl_->startup_boot_program = config.boot;
    // Project-visible configuration projection. The reference stores these in
    // CDynamicVariables, a different container from native script CVariables.
    // CHARSET now selects the explicit native IET/raw script owner. The INI
    // source codec has already yielded UTF8 BOOT/SidePicture provider keys;
    // ASB's wire decoder remains independently selected.
    set_variable("ini.Width", config.width);
    set_variable("ini.Height", config.height);
    set_variable("ini.SideCut", std::int32_t{config.side_cut ? 1 : 0});
    set_variable("ini.SidePicture", config.side_picture);
    set_variable("ini.SurfaceCacheSize", config.surface_cache_size);
    set_variable("ini.FontCacheSize", config.font_cache_size);
    set_variable("ini.PowerSaving", config.power_saving);
    set_variable("ini.Boot", config.boot);
    set_variable("ini.Charset", config.charset);
    set_variable("ini.NoSave", std::int32_t{config.no_save ? 1 : 0});
    set_variable("ini.DebugMode", config.debug_mode);
    set_variable("ini.DebugLevel", config.debug_level);
    // The reference Init seeds this search member without opening it eagerly.
    impl_->macros.add({"macroadd", {{"file", "macro.iet"}}, {}, -1});
    // Use the existing content-selected IET/ASB loader, protected loading Lua,
    // canonical registered ID and ordinary scheduler start. start_script clears
    // its existing FIFO/local/wait continuation state; it is not full native Init.
    const auto loaded = load_script_program(config.boot);
    if (!loaded) throw std::runtime_error("startup BOOT was not found in the explicit Runtime resources: " + config.boot);
    start_script(*loaded);
}
Runtime::~Runtime() {
    // Finalizers may enter the public Runtime API. Close the VM before
    // member destruction retires the queues used by SlotExecution.
    if (impl_) impl_->close_owned_lua();
}
#include "runtime_slots_public.inc"
bool Runtime::initialize_runtime_owner(bool restore) {
    auto& old = *impl_;
    old.require_normal_initialization_boundary();
    old.revoke_touch_release();
    if (old.bows_transition_completed) old.accept_bows_transition();
    const bool was_running = old.running;
    old.running = true; old.slot_busy = true;
    try {
        // These are real old-owner effects, in the reference order. The out
        // listener observes GlyphOff, old allow/waits and the published off
        // status. Its writes precede the fresh/restore bank selection below.
        auto glyph = old.stage_glyph_off();
        old.precheck_glyph_visibility(glyph.get());
        old.commit_glyph_off(glyph.get());
        auto disabled = old.automode;
        const auto effects = set_automode_mode(disabled, false, false, old.automode_wait_context());
        old.publish_automode(std::move(disabled), effects);
        // Restore the original held cells before replacing their owner. A
        // reused layer name cannot become a restoration target. This consumes
        // only the real temporary-drag lifecycle, without a hide-out event.
        // Ending project hide here is Bridge owner-retirement policy, so a
        // later preparation failure leaves no hide latch paired with status0.
        auto drag = old.prepare_temporary_drag_restore();
        if (old.hide_previous_status) old.text_layers.transition_alpha(true);
        old.precheck_temporary_drag(drag);
        old.commit_temporary_drag_restore(std::move(drag));
        old.hide_previous_status.reset(); old.hide_text_activity.reset();
        old.project_message_hidden = false; old.hide_uses_alpha = false;
        if (old.script.started()) old.script.set_status(0);
        old.click_waiting = false;
        old.sync_touch_hold_from_status();
        old.automode.allow = false;
        old.slot_reconstruction = true;

        // The replaced session's queued Surface preloads are obsolete: publication
        // retires this cache and stops its workers. Cancel them now so the joint
        // credit charges only pixels that can still be acquired. Project policy;
        // what native Init(true) does to the Surface load queue is not established.
        if (old.surfaces) (void)old.surfaces->clear_pending();
        const auto maximum = old.slot_options ? old.slot_options->preparation_bytes
                                              : RuntimeSlotOptions{}.preparation_bytes;
        Impl::SlotPreparationCredit preparation{maximum};
        preparation.charge(old.normal_initialization_retained_bytes(maximum));
        for (const auto& retired : retired_slot_owners_)
            preparation.charge(retired->normal_initialization_retained_bytes(maximum));
        for (const auto& cache : retired_slot_surfaces_) Impl::charge_slot_surface(preparation, *cache);
        const auto reserved_banks = old.variables.byte_count() + old.read_tracking.byte_count();
        preparation.charge(reserved_banks);
        preparation.charge(old.script.registry_byte_count());
        // Callback copies in embedding options may throw or enter a public API.
        // The existing serial flags protect the live owner while the candidate
        // is prepared; a failure retains the already published native prefix.
        auto options = old.rebuild_options;
        options.variable_persistence.reset(); options.system_configuration.reset(); options.story_slots.reset();
        options.startup_metadata.reset(); options.enable_readonly_lua_io = false;
        options.enable_lua_system_services = false; options.initialize_lua_platform_variables = false;
        options.enable_lua_pluto = false; options.lua_pluto_write_format = LuaPlutoWriteFormat::native_data_le64;
        auto next = std::make_unique<Impl>(old.host, old.mounted_resources, std::move(options), true,
                                          old.idle_file_pixel_budget);
        next->runtime_owner = this; next->restore_preparing = true; next->normal_initialization_owner = true;
        next->rebuild_options = old.rebuild_options; next->slot_options = old.slot_options;
        next->variables = old.variables;
        while (next->variables.scope_depth()) next->variables.pop_scope();
        next->read_tracking = old.read_tracking;
        if (!restore) {
            initialize_startup_defaults(next->variables);
            if (old.variable_persistence) old.variable_persistence->load(next->variables, next->read_tracking);
            set_fixed_system_variables(next->variables, old.rebuild_options.startup_metadata.value_or(StartupMetadata{}));
        }
        preparation.charged -= reserved_banks;
        preparation.charge(next->normal_initialization_retained_bytes(maximum));
        // The registry reservation precedes its source snapshot allocation.
        // Completed loader bodies and original raw ScriptTag charset survive.
        auto programs = old.script.registered_programs(std::min(preparation.available()
            + old.script.registry_byte_count(), ScriptScheduler::maximum_registry_snapshot_bytes));
        for (auto& program : programs)
            next->script.register_program(std::move(program.name), std::move(program.blocks), std::move(program.labels));
        next->script.prepare_registry_adoption(old.script);
        // Command/filter handlers move only at the nonthrowing publication
        // boundary. Never copy arbitrary registered native callables here.
        next->magic_paths.restore_snapshot(old.magic_paths.snapshot());
        next->random_generator = old.random_generator;
        next->log_options = old.log_options; next->debug_command = old.debug_command;
        next->audio.prepare_handle_adoption(old.audio);
        next->audio.fades()->prepare_registration_adoption(*old.audio.fades());
        next->audio.set_output_muted(old.audio.output_muted());
        next->layer_timeline.prepare_registration_adoption(old.layer_timeline);
        next->layers.retain_id_high_water(old.layers); next->layers.retain_id_high_water(old.current_layers);
        next->current_layers.retain_id_high_water(old.layers); next->current_layers.retain_id_high_water(old.current_layers);
        next->slot_capture_sequence = old.slot_capture_sequence;
        next->macros.add({"macroadd", {{"file", "macro.iet"}}, {}, -1});
        next->apply_audio_system_variables();
        next->slot_input_baseline = old.host->input();
        next->slot_input_baseline.touches.clear(); next->slot_input_baseline.touch_count = 0;
        for (auto& key : next->slot_input_baseline.keys) { const auto down = key.second.down; key.second = {}; key.second.down = down; }
        next->slot_input_baseline_active = true;
        if (bool(old.video) != bool(next->video))
            throw std::logic_error("normal initialization changed its configured video service owner");
        if (old.video) next->video->prepare_handle_adoption(*old.video);
        // Recheck the real live/candidate owners after all variable/cache/graph
        // preparation; asynchronous Surface reservations are included by the
        // existing joint credit consumer without cancelling old worker jobs.
        Impl::SlotPreparationCredit final_credit{maximum};
        final_credit.charge(old.normal_initialization_retained_bytes(maximum));
        for (const auto& retired : retired_slot_owners_)
            final_credit.charge(retired->normal_initialization_retained_bytes(maximum));
        for (const auto& cache : retired_slot_surfaces_) Impl::charge_slot_surface(final_credit, *cache);
        final_credit.charge(next->normal_initialization_retained_bytes(maximum));
        publish_slot_owner(std::move(next));
        // Slider closures belong to the replaced widget graph. Retire registry
        // refs only after the stable Lua cell points to the new live owner.
        for (const auto& callback : old.slider_callbacks) {
            luaL_unref(impl_->lua, LUA_REGISTRYINDEX, callback.second);
            impl_->lua_context->callback_charsets.erase(callback.second);
        }
        old.slider_callbacks.clear();
        old.slot_busy = false; old.slot_reconstruction = false; old.running = was_running;
        auto& live = *impl_;
        live.running = was_running;
        auto boot = live.startup_boot_program;
        const auto loaded = live.ensure_script_program(boot);
        if (loaded && !live.script.restart(boot, live.commands, live.variables))
            throw std::logic_error("Boot cache entry vanished after normal initialization");
        return loaded;
    } catch (...) {
        old.slot_busy = false; old.slot_reconstruction = false; old.running = was_running;
        if (old.retired) impl_->running = was_running;
        throw;
    }
}
bool Runtime::initialize(bool restore) {
    SlotExecution execution(*this);
    if (impl_->running) throw std::logic_error("external initialization during Runtime execution is unsupported");
    return initialize_runtime_owner(restore);
}
HttpDispatchResult Runtime::dispatch_http_lua_post(std::string_view source, std::string_view function,
                                                 const HttpResponseService::Consumer& consume) {
    SlotExecution execution(*this);
    impl_->require_surface_owner();
    if (impl_->running || impl_->reading_script_resource || impl_->loading_asb_program)
        throw std::logic_error("HTTP request during execution/loading is unsupported");
    return impl_->http.dispatch_lua_post(source, function,
        [this](std::string_view text) -> HttpLuaResult {
            try { impl_->execute(text, "http"); return {}; }
            catch (const std::exception& error) {
                impl_->record("http_lua_load_error", "http", error.what());
                return {false, error.what()};
            }
        }, [this](std::string_view path) -> HttpLuaResult {
            auto& self = *impl_;
            const int base = lua_gettop(self.lua);
            const auto depth = self.callback_frames.size();
            if (depth >= 32) throw std::length_error("HTTP callback nesting exceeds 32");
            try {
                Impl::validate_handler_path(path);
                self.callback_frames.push_back({-1, std::string(path), {}});
                self.running = true;
                lua_rawgeti(self.lua, LUA_REGISTRYINDEX, self.handler_trampoline);
                const int status = lua_pcall(self.lua, 0, 0, 0);
                HttpLuaResult result;
                if (status != 0) {
                    result.success = false;
                    result.error = lua_type(self.lua, -1) == LUA_TSTRING
                        ? Impl::string_arg(self.lua, -1) : std::string_view("non-string Lua error");
                    self.record("http_lua_call_error", path, result.error);
                }
                lua_settop(self.lua, base); self.callback_frames.resize(depth); self.running = false;
                return result;
            } catch (const std::invalid_argument& error) {
                lua_settop(self.lua, base); self.callback_frames.resize(depth); self.running = false;
                self.record("http_lua_call_error", path, error.what());
                return {false, error.what()};
            } catch (...) {
                lua_settop(self.lua, base); self.callback_frames.resize(depth); self.running = false;
                throw;
            }
        }, consume);
}
std::string Runtime::http_response() const { return impl_->http.copy_response(); }
std::string Runtime::export_variable_state() const {
    impl_->require_surface_owner();
    if (impl_->running || impl_->reading_script_resource || impl_->loading_asb_program)
        throw std::logic_error("variable-state export during execution/loading is unsupported");
    FlatMemoryWriter writer;
    write_variable_state(writer, impl_->variables.snapshot());
    return wrap_flat_memory_payload(writer.payload());
}
void Runtime::import_variable_state(std::string_view envelope) {
    impl_->require_surface_owner();
    if (impl_->running || impl_->reading_script_resource || impl_->loading_asb_program || impl_->script.call_depth())
        throw std::logic_error("variable-state import during execution/loading or owned script calls is unsupported");
    FlatMemoryReader reader(unwrap_flat_memory_payload(envelope));
    auto restored = read_variable_state(reader);
    if (reader.remaining()) throw std::invalid_argument("variable-state payload has trailing bytes");
    impl_->variables.restore(restored);
}
void Runtime::run(std::string_view source, const char* chunk_name,EngineCharset source_charset) {
    SlotExecution execution(*this);
    try { impl_->execute(source, chunk_name,nullptr,false,source_charset); }
    catch (...) { release_retired_slot_owners(); throw; }
    release_retired_slot_owners();
}
void Runtime::run_resource(std::string_view path) {
    SlotExecution execution(*this);
    if (impl_->running) throw std::logic_error("Runtime execution is not reentrant");
    const auto key = impl_->magic_paths.resolve(path);
    std::optional<std::string> bytes;
    {
        // Window ingress must not dispatch from the entry-resource provider.
        const bool previous = impl_->reading_script_resource;
        impl_->reading_script_resource = true;
        struct Reset { bool& value; bool previous; ~Reset() { value = previous; } } reset{impl_->reading_script_resource, previous};
        bytes = key ? impl_->resources->read(*key) : std::nullopt;
    }
    if (!bytes) throw std::runtime_error("entry resource not found in explicit mounts: " + std::string(path));
    impl_->frames.push_back({*key, std::move(*bytes), "@" + *key});
    try { impl_->execute(impl_->frames.back().bytes, impl_->frames.back().chunk_name.c_str()); }
    catch (...) { impl_->frames.clear(); throw; }
    impl_->frames.clear();
}
void Runtime::register_command(std::string name, CommandHandler handler) {
    if (impl_->running) throw std::logic_error("command registration during execution is unsupported");
    validate_tag(ScriptTag{name, {}, {}, -1});
    const auto route = builtin_command_route(name);
    if (conditional_command(route)
        || route == "var" || route == "debug" || route == "debugprint" || route == "wait" || route == "skip" || route == "automode" || route == "lua" || route == "jump" || route == "call" || route == "return" || route == "exit" || route == "calllua" || route == "seplay" || route == "splay" || route == "sxfade"
        || route == "sestop" || route == "sefade" || route == "sepan"
        || route == "sstop" || route == "sfade" || route == "span"
        || Impl::sound_finish_command(route)
        || Impl::video_finish_command(route)
        || route == "setonpush" || route == "delonpush"
        || impl_->mode_events.handles(route)
        || impl_->window_events.handles(route)
        || route == "macroadd" || route == "macrodel" || route == "autosave"
        || route == "alreadyread"
        || route == "exec" || route == "keyconfig" || route == "avoid"
        || route == "voice" || route == "/voice" || route == "writebacklog" || route == "backlog" || route == "backloglayer" || route == "rp" || route == "stop" || route == "@" || route == "chgmsg" || route == "/chgmsg" || route == "dialog"
        || route == "scein" || route == "sceout" || route == "tweenset" || route == "/tweenset"
        || route == "anime" || route == "video" || route == "lyshader"
        || route == "hide" || route == "rclick"
        || ((route == "caption" || route == "mouse")
            && impl_->reference_commands.profile == ReferenceCommandProfile::android_arm64_rev3294))
        throw std::logic_error("command name belongs to a builtin subset");
    if (impl_->lua_commands.count(name)) throw std::logic_error("command name belongs to a Lua handler");
    if (!handler) { impl_->native_commands.erase(name); return; }
    if (!impl_->native_commands.count(name) && impl_->native_commands.size() + impl_->lua_commands.size() >= 256)
        throw std::length_error("registered command count exceeds 256");
    impl_->native_commands.insert_or_assign(std::move(name), std::move(handler));
}
void Runtime::dispatch_tag(const ScriptTag& tag) {
    SlotExecution execution(*this);
    if (impl_->window_events.handles(tag.name)) impl_->require_input_owner();
    if (Impl::sound_finish_command(tag.name)) impl_->require_audio_owner();
    impl_->external_operation(impl_->dispatch_trampoline, &tag, 256);
}
LuaCallStats Runtime::lua_call_stats() const {
    impl_->require_input_owner();
    return {impl_->lua_call_count, impl_->lua_call_failures, impl_->lua_call_frames.size()};
}
ReferenceCommandStats Runtime::reference_command_stats() const noexcept { return impl_->reference_commands; }
SkipCommandState Runtime::skip_command_state() const {
    impl_->require_input_owner();
    return impl_->skip;
}
AutomodeCommandState Runtime::automode_command_state() const {
    impl_->require_input_owner();
    return impl_->automode;
}
bool Runtime::read_tracking_enabled() const {
    impl_->require_input_owner();
    return impl_->read_tracking.enabled();
}
bool Runtime::has_read_script_block(std::string_view file, std::int32_t index) const {
    impl_->require_input_owner();
    return impl_->read_tracking.is_read(file, index);
}
std::vector<std::string> Runtime::macro_files() const {
    impl_->require_input_owner();
    return impl_->macros.files();
}
std::int32_t Runtime::autosave_mode() const {
    impl_->require_input_owner();
    return impl_->autosave.mode();
}
std::optional<BacklogPage> Runtime::backlog_page(std::size_t index) const {
    impl_->require_input_owner(); return impl_->backlog.page(index);
}
std::size_t Runtime::backlog_size() const {
    impl_->require_input_owner(); return impl_->backlog.size();
}
bool Runtime::backlog_write_enabled() const {
    impl_->require_input_owner(); return impl_->backlog.write_enabled();
}
BacklogViewStatus Runtime::backlog_view_status() const {
    impl_->require_input_owner();
    impl_->refresh_backlog_views();
    const auto& view=impl_->backlog_view;
    if (!view) return {};
    return {view->active(),impl_->backlog_previous_status.has_value(),view->mode(),view->size(),
            view->display_pages(),view->top(),view->scroll_minimum()};
}
std::optional<BacklogViewSnapshot> Runtime::backlog_view_snapshot() const {
    impl_->require_input_owner();
    if (!impl_->backlog_view) return {};
    return impl_->backlog_view->snapshot();
}
void Runtime::scroll_backlog(float delta) {
    impl_->require_input_owner();
    if (!impl_->backlog_view || impl_->backlog_previous_status
        || impl_->backlog_view->mode()!=BacklogViewMode::scroll)
        throw std::logic_error("scroll ingress requires an actual bound scroll backlog owner");
    impl_->refresh_backlog_views();
    impl_->backlog_view->scroll_by(delta);
}
BacklogAppendResult Runtime::commit_text_backlog(std::optional<std::string_view> mode) {
    impl_->require_input_mutation();
    const auto selected = impl_->text_layers.snapshot().text.selected;
    const auto found = impl_->pending_history.find(selected);
    BacklogPage page;
    page.start_fonts = impl_->text_layers.page_start_fonts();
    const auto owner=impl_->text_layers.actual_timeline().message_owner(selected);
    if(impl_->text_layers.owner_has_logical_polygon_hierarchy(owner))
        page.logical_bounds=text_polygon_envelope(impl_->text_layers.owner_polygons(owner));
    if (found != impl_->pending_history.end()) page.tags = found->second.capture();
    const auto annotation = impl_->variables.peek("s.backlog.annotation");
    if (annotation) page.annotation = script_value_text(*annotation);
    page = impl_->prepare_recorded_backlog_page(std::move(page), owner);
    const auto result = impl_->backlog.append_page(page, mode);
    if (found != impl_->pending_history.end()) {
        impl_->pending_history_bytes -= found->second.bytes;
        impl_->pending_history.erase(found);
    }
    return result;
}
TextLayersSnapshot Runtime::text_layers_snapshot() const {
    impl_->require_input_owner(); return impl_->text_layers.snapshot();
}
std::vector<RuntimeTextLink> Runtime::text_links(std::string_view message) const {
    impl_->require_input_owner();
    std::vector<RuntimeTextLink> result;
    for(const auto& identity:impl_->text_layers.message_identities()) {
        if(identity.id!=message)continue;
        for(const auto id:impl_->text_layers.owner_link_identities(identity.owner)) {
            RuntimeTextLink link;link.container_=impl_->primary_text_owner;
            link.text_=identity.owner;link.link_=id;result.push_back(std::move(link));
        }
        break;
    }
    return result;
}
void Runtime::set_text_link_callbacks(const RuntimeTextLink& link,const TextLinkCallbacks& callbacks) {
    SlotExecution execution(*this);impl_->require_input_mutation();
    const auto container=link.container_.lock();
    if(!container || container.get()!=impl_->primary_text_owner.get())
        throw std::invalid_argument("Link callback receiver belongs to a retired or foreign Runtime");
    const auto identities=impl_->text_layers.message_identities();
    if(std::none_of(identities.begin(),identities.end(),[&](const auto& value){return value.owner==link.text_;}))
        throw std::invalid_argument("Link callback message is no longer current");
    struct CopyGuard { bool& flag; explicit CopyGuard(bool& v):flag(v){flag=true;} ~CopyGuard(){flag=false;} } guard(impl_->editing_layer_state);
    Impl::GenericUiCallbackScope callback_scope(*impl_);
    impl_->text_layers.set_link_callbacks(link.text_,link.link_,callbacks);
}
std::vector<LayerTreeEntry> Runtime::layer_tree_snapshot(bool pending) const {
    impl_->require_input_owner();
    const auto& tree = pending ? impl_->layers : impl_->visible_layer_tree();
    std::vector<LayerTreeEntry> result;
    result.reserve(tree.size());
    for (const auto& entry : tree.entries()) result.push_back(entry.second);
    return result;
}
std::optional<LayerEventNodeState> Runtime::layer_event_state(std::string_view name, bool pending) const {
    impl_->require_input_owner();
    const auto& tree = pending ? impl_->layers : impl_->visible_layer_tree();
    const auto layer = tree.lookup(name);
    if (!layer) return std::nullopt;
    if (pending && impl_->buffered_layers() && (impl_->forked_layer_states.count(layer->id)
        || !impl_->layer_scene.contains(layer->id))) return impl_->pending_layer_events.state(layer->id);
    return impl_->native_layer_events.state(layer->id);
}
void Runtime::begin_layer_drag(std::string_view name) {
    impl_->require_input_mutation();
    const auto layer = impl_->visible_layer_tree().lookup(name);
    if (!layer || layer->kind != LayerTreeKind::wrapped)
        throw std::invalid_argument("explicit drag requires an existing wrapped layer");
    if (impl_->message_roots.count(layer->id)) throw std::logic_error("message root drag is unsupported");
    impl_->begin_native_drag(layer->id);
}
void Runtime::bind_layer_event(std::string_view layer, unsigned type, const EventRecord& event,
                               bool repeated) {
    impl_->require_input_mutation();
    if (impl_->reading_script_resource)
        throw std::logic_error("layer event binding during resource reading is unsupported");
    const auto found = impl_->layers.lookup(layer);
    if (!found || found->kind != LayerTreeKind::wrapped)
        throw std::invalid_argument("layer event requires an existing wrapped numeric layer");
    if (impl_->message_roots.count(found->id)) throw std::logic_error("message root pointer/link events are unsupported");
    impl_->layer_input.bind(found->id, type, event, repeated);
}
void Runtime::unbind_layer_event(std::string_view layer, unsigned type) {
    impl_->require_input_mutation();
    const auto found = impl_->layers.lookup(layer);
    if (!found || found->kind != LayerTreeKind::wrapped)
        throw std::invalid_argument("layer event requires an existing wrapped numeric layer");
    impl_->layer_input.erase(found->id, type);
}
void Runtime::clone_layer(std::string_view source,std::string_view destination,bool copy_state) {
    SlotExecution execution(*this);impl_->copy_actual_wrapper(source,destination,copy_state,false);
}
void Runtime::assign_layer(std::string_view destination,std::string_view source) {
    SlotExecution execution(*this);impl_->copy_actual_wrapper(source,destination,true,true);
}
void Runtime::set_layer_properties(std::string_view layer,const LayerDirectPropertyUpdate& update) {
    impl_->require_input_mutation();
    impl_->set_layer_direct_properties(layer,update);
}
std::optional<LayerLogicalGeometry> Runtime::layer_logical_geometry(std::string_view name,bool pending) const {
    impl_->require_input_owner();
    const auto selected=impl_->select_layer_property(name,pending);
    if (!selected) return {};
    const auto& states=selected->current ? impl_->layer_interactions : impl_->pending_layer_interactions;
    return selenis::layer_logical_geometry(selected->scene->node(selected->id),states.at(selected->id).transform);
}
std::optional<LayerRenderStyle> Runtime::layer_render_style(std::string_view name,bool pending) const {
    impl_->require_input_owner();
    const auto selected=impl_->select_layer_property(name,pending);
    return selected ? std::optional<LayerRenderStyle>(selected->scene->node(selected->id).style) : std::nullopt;
}
std::optional<LayerSurfaceAlias> Runtime::layer_surface(std::string_view name,bool pending) const {
    impl_->require_input_owner();
    const auto selected=impl_->ordinary_layer_property_view(name,pending);
    if (!selected) return std::nullopt;
    const auto value=selected->snapshot();
    if (value.node.kind!=SceneNodeKind::group || value.animation_state) return selected->surface();
    const bool next=pending && impl_->buffered_layers();
    const auto& tree=next ? impl_->layers : impl_->visible_layer_tree();
    const auto actual=tree.lookup(name);
    if (!actual) return std::nullopt;
    const auto& scene=next ? impl_->pending_layer_scene : impl_->layer_scene;
    const auto binding=impl_->layer_property_banks.find(actual->id);
    if(binding!=impl_->layer_property_banks.end() && binding->second.deep_domain()) {
        impl_->actual_factory->qualify(binding->second);
        if(const auto group=binding->second.actual_group()) return group->surface();
    }
    const auto source=scene.intermediate_surface(actual->id);
    return LayerSurfaceAlias{source ? LayerSurfaceAvailability::available : LayerSurfaceAvailability::absent,{},source};
}
std::optional<LayerPropertyView> Runtime::layer_property_view(std::string_view name,bool pending) const {
    impl_->require_input_owner();
    // The installed widget outer property can be observed without claiming
    // native specialized listener/hit or internal track/thumb qualification.
    const auto selected=impl_->select_layer_property(name,pending);
    if (selected && (impl_->sliders.count(selected->id) || impl_->backlog_roots.count(selected->id)))
        return impl_->ordinary_property_view(selected->id,pending);
    return impl_->ordinary_layer_property_view(name,pending);
}
bool Runtime::set_native_layer_listener(std::string_view name,LayerEventType type,
        const OwnedEventCallback& callback,bool penetration,bool pending) {
    SlotExecution execution(*this);impl_->require_input_owner();
    if(impl_->editing_layer_state)throw std::logic_error("recursive layer callback target copying is unsupported");
    const auto view=impl_->ordinary_layer_property_view(name,pending);
    if(!view)return false;
    const auto selected=impl_->select_layer_property(name,pending);
    if(!selected)return false;
    struct CopyGuard { bool& flag; explicit CopyGuard(bool& v):flag(v){flag=true;} ~CopyGuard(){flag=false;} } guard(impl_->editing_layer_state);
    Impl::GenericUiCallbackScope callback_scope(*impl_);
    const auto write=[&](const LayerPropertyView& receiver,bool current) {
        auto& registry=current ? impl_->native_layer_events : impl_->pending_layer_events;
        const auto& scene=current ? impl_->layer_scene : impl_->pending_layer_scene;
        const auto& states=current ? impl_->layer_interactions : impl_->pending_layer_interactions;
        if(registry.holder(selected->id)!=receiver.event_state())
            throw std::logic_error("listener receiver is not the selected actual property cell");
        LayerEventWriteContext context;context.enable_after_listener_write=false;
        context.visible=impl_->native_layer_visible(selected->id,&scene);
        if(registry.needs_rollout_seed(selected->id,type,context.visible)) {
            context.current_hit=impl_->native_layer_hit(selected->id,nullptr,nullptr,&scene,&states);
            // This prefix survives a later target-copy failure in this bank.
            if(!registry.set_previous_hit(selected->id,*context.current_hit))return false;
        }
        auto staged=registry;
        if(!staged.set_listener(selected->id,type,callback,penetration,context))return false;
        auto publication=impl_->prepare_event_publication({&staged});
        impl_->commit_event_publication(std::move(publication));registry.swap(staged);return true;
    };
    if(!write(*view,selected->current))return false;
    // The ordinary wrapper writes current before a distinct next cell. Each
    // completed write survives failure while copying the following target.
    // An explicitly selected pending leaf remains a single-bank operation.
    if(!pending && impl_->buffered_layers() && impl_->pending_layer_scene.contains(selected->id)) {
        const auto next=impl_->ordinary_property_view(selected->id,true);
        if(!next.same_owner(*view))return write(next,false);
    }
    return true;
}
std::optional<OwnedLayerListener> Runtime::copy_native_layer_listener(std::string_view name,
        LayerEventType type,bool pending) {
    SlotExecution execution(*this);impl_->require_input_owner();
    if(impl_->editing_layer_state)throw std::logic_error("recursive stored callback copying is unsupported");
    const auto view=impl_->ordinary_layer_property_view(name,pending);
    if(!view)return {};
    const auto selected=impl_->select_layer_property(name,pending);
    if(!selected)return {};
    auto& registry=selected->current ? impl_->native_layer_events : impl_->pending_layer_events;
    if(registry.holder(selected->id)!=view->event_state())
        throw std::logic_error("stored listener is not the selected actual property cell");
    struct CopyGuard { bool& flag; explicit CopyGuard(bool& v):flag(v){flag=true;} ~CopyGuard(){flag=false;} } guard(impl_->editing_layer_state);
    Impl::GenericUiCallbackScope callback_scope(*impl_);
    return registry.copy_listener(selected->id,type);
}
bool Runtime::set_native_layer_listener_enabled(std::string_view name,LayerEventType type,
        bool enabled,bool pending) {
    SlotExecution execution(*this);impl_->require_input_mutation();
    const auto view=impl_->ordinary_layer_property_view(name,pending);
    if(!view)return false;
    const auto selected=impl_->select_layer_property(name,pending);
    if(!selected)return false;
    auto& registry=selected->current ? impl_->native_layer_events : impl_->pending_layer_events;
    if(registry.holder(selected->id)!=view->event_state())
        throw std::logic_error("listener mode is not bound to the selected actual property cell");
    return registry.set_mode(selected->id,type,enabled);
}
void Runtime::set_layer_events_suppressed(bool suppressed) {
    impl_->require_input_mutation(); impl_->layer_events_suppressed = suppressed;
}
std::size_t Runtime::pending_deferred_layer_events() const noexcept {
    return impl_->deferred_layer_events.size();
}
bool Runtime::project_message_hidden() const noexcept { return impl_->project_message_hidden; }
void Runtime::prepare_text() {
    impl_->require_input_mutation();
    if (impl_->scene_transition)
        throw std::logic_error("external text preparation during a Scene transition is unsupported");
    impl_->text_layers.prepare_text();
    for (const auto& item : impl_->message_roots) {
        if (!impl_->layer_scene.contains(item.first)) continue;
        auto next_envelope = impl_->text_layers.owner_logical_envelope(item.second,false,impl_->layer_scene.node_readonly(item.first).logical_envelope);
        if (Impl::same_logical_envelope(impl_->layer_scene.node_readonly(item.first).logical_envelope, next_envelope))
            continue;
        auto node = impl_->layer_scene.node(item.first);
        node.logical_envelope = std::move(next_envelope);
        try {
            impl_->layer_scene.update(item.first, std::move(node));
        } catch (...) {}
    }
}
DrawList Runtime::draw_list(unsigned width, unsigned height, Color clear) const {
    impl_->require_input_owner();
    validate_draw_list({width, height, clear, {}}, impl_->layer_scene_policy.render);
    if (impl_->has_fullscreen_video()) return impl_->fullscreen_video_frame(width, height, clear);
    if (impl_->scene_transition
        && (width != impl_->scene_transition->width || height != impl_->scene_transition->height))
        throw std::logic_error("active Scene transition requires its captured viewport");
    try {
        impl_->display_emote_layers(impl_->layer_scene, impl_->layer_interactions, false);
        impl_->display_layer_videos(impl_->layer_scene, impl_->layer_interactions);
        return impl_->published_scene_frame(width, height, clear);
    } catch (...) {
        impl_->rollback_bows_transition();
        throw;
    }
}
DrawList Runtime::pending_layer_draw_list(unsigned width, unsigned height, Color clear) const {
    impl_->require_input_owner();
    validate_draw_list({width, height, clear, {}}, impl_->layer_scene_policy.render);
    if (!impl_->buffered_layers()) {
        impl_->display_emote_layers(impl_->layer_scene, impl_->layer_interactions, false);
        impl_->display_layer_videos(impl_->layer_scene, impl_->layer_interactions, false);
        return impl_->ordinary_frame(impl_->layer_scene, width, height, clear, {}, 0, 0, false);
    }
    Scene pending(impl_->layer_scene_policy);
    pending.copy_from(impl_->pending_layer_scene, SceneRenderStateCopy::shared);
    auto states = impl_->pending_layer_interactions;
    impl_->refresh_frame_nodes(pending,states);
    impl_->display_emote_layers(pending, states, true);
    impl_->display_layer_videos(pending, states, false);
    return impl_->ordinary_frame(pending, width, height, clear, {}, 0, 0, false, {}, {}, true, &states);
}
std::size_t Runtime::pending_layer_tweens() const {
    impl_->require_input_owner();
    // Queries settle the same already-released receivers as outer command
    // ingress. This cancels retired work without sampling a setter or clock.
    if(!slot_execution_depth_ && !slot_retiring_)impl_->retire_missing_layer_tween_owners();
    return impl_->layer_timeline.size();
}
void Runtime::dispatch_save_request(SaveTrigger trigger, const ScriptTag& tag,
                                    const SaveIntentCallback& consume) {
    impl_->require_input_mutation();
    if (impl_->scene_transition)
        throw std::logic_error("save dispatch during a Scene transition is unsupported");
    const auto intent = resolve_save_intent(impl_->autosave, trigger, tag);
    // Retain the execution guard across arbitrary host callbacks.
    impl_->running = true;
    try {
        dispatch_save_intent(intent, consume);
        impl_->running = false;
    } catch (...) {
        impl_->running = false;
        throw;
    }
}
bool Runtime::set_automode_activity(bool enabled, bool force) {
    SlotExecution execution(*this);
    impl_->require_input_mutation();
    auto next = impl_->automode;
    const auto effects = set_automode_mode(next, enabled, force, impl_->automode_wait_context());
    impl_->publish_automode(std::move(next), effects);
    return !effects.permission_denied;
}
void Runtime::set_skip_activity(bool command_skip, bool control_skip) {
    SlotExecution execution(*this);
    impl_->require_input_mutation();
    if (!impl_->skip.allow && (command_skip || control_skip))
        throw std::logic_error("project skip activity requires skip permission");
    auto next = impl_->skip;
    auto effects = set_command_skip_mode(next, command_skip, false);
    effects.status_value = std::int32_t{command_skip ? 1 : 0};
    impl_->publish_command_skip(next, effects);
    if (control_skip && !impl_->skip.allow)
        throw std::logic_error("control skip permission changed during command callback");
    impl_->publish_control_skip(control_skip, true);
}
void Runtime::enqueue_tag(const ScriptTag& tag) { impl_->commands.push(tag); }
std::size_t Runtime::pump_commands(std::size_t budget) {
    SlotExecution execution(*this);
    if (budget < 1 || budget > 4096) throw std::invalid_argument("command pump budget must be from 1 to 4096");
    return impl_->external_operation(impl_->pump_trampoline, nullptr, budget);
}
std::size_t Runtime::pending_commands() const noexcept { return impl_->commands.size(); }
void Runtime::clear_commands() {
    if(impl_->slot_reconstruction)throw std::logic_error("queue mutation during joint preparation is unsupported");
    impl_->commands.clear();
    impl_->touch_release.queued_wait.reset();
}
void Runtime::register_program(std::string id, std::vector<ScriptTag> blocks, std::map<std::string, std::size_t> labels) {
    if (impl_->running) throw std::logic_error("program registration during execution is unsupported");
    impl_->script.register_program(std::move(id), std::move(blocks), std::move(labels));
}
std::optional<std::string> Runtime::load_script_program(std::string_view logical_id) {
    impl_->require_audio_owner();
    if (impl_->running || impl_->reading_script_resource || impl_->loading_asb_program)
        throw std::logic_error("external lazy script loading during execution/loading is unsupported");
    impl_->script_query_file.assign(logical_id); impl_->validate_query_id();
    std::string selected(logical_id);
    return impl_->ensure_script_program(selected) ? std::optional<std::string>(std::move(selected)) : std::nullopt;
}
AsbDocument Runtime::read_asb_resource(std::string_view path) {
    if (impl_->running) throw std::logic_error("ASB resource reading during execution is unsupported");
    impl_->running = true; impl_->reading_script_resource = true;
    try {
        const auto key = impl_->magic_paths.resolve(path);
        auto bytes = key ? read_resource_file(*impl_->resources, *key) : std::nullopt;
        if (!bytes) throw std::runtime_error("ASB resource not found in explicit mounts: " + std::string(path));
        auto document = decode_asb(*bytes, *key, impl_->asb_identifier_policy);
        impl_->running = false; impl_->reading_script_resource = false;
        return document;
    } catch (...) { impl_->running = false; impl_->reading_script_resource = false; throw; }
}
ScriptResourceInfo Runtime::register_asb_program(std::string id, std::string_view path) {
    auto document = read_asb_resource(path);
    for (const auto& block : document.blocks)
        if (block.name == "lua")
            throw std::invalid_argument("ASB loader-time lua blocks are unsupported: " + document.source);
    ScriptResourceInfo result{std::move(document.source), document.serialized_record_count,
                              document.blocks.size(), std::move(document.record_offsets), document.labels};
    impl_->script.register_program(std::move(id), std::move(document.blocks), std::move(document.labels));
    return result;
}
ScriptResourceInfo Runtime::load_asb_program(std::string id, std::string_view path) {
    auto document = read_asb_resource(path);
    std::vector<std::pair<std::size_t, std::string>> bodies;
    for (std::size_t index = 0; index < document.blocks.size(); ++index) {
        auto& block = document.blocks[index];
        if (block.name != "lua") continue;
        auto body = block.parameters.try_emplace("script", "").first;
        bodies.emplace_back(index, std::move(body->second));
        body->second.clear(); block.loader_lua_complete = true;
    }
    impl_->script.check_program(id, document.blocks, document.labels);
    ScriptResourceInfo result{std::move(document.source), document.serialized_record_count,
                              document.blocks.size(), std::move(document.record_offsets), document.labels,
                              bodies.size(), 0};
    const auto chunk_name = "@" + result.source;
    impl_->loading_asb_program = true;
    try {
        for (const auto& body : bodies) {
            bool compiled = false;
            try { impl_->execute(body.second, chunk_name.c_str(), &compiled, false,
                document.blocks.at(body.first).string_charset); }
            catch (const std::runtime_error& error) {
                ++result.lua_failures;
                const auto line = std::to_string(document.blocks[body.first].line);
                const auto detail = std::string_view(error.what()).substr(0, 2000);
                const auto message = "line " + line + ": " + std::string(detail);
                impl_->record(compiled ? "asb_lua_runtime_error" : "asb_lua_compile_error", result.source, message);
                impl_->write_host_log(1, result.source + "(" + line + "): [Lua] " + std::string(detail));
            }
        }
        impl_->script.register_program(std::move(id), std::move(document.blocks), std::move(document.labels));
        impl_->loading_asb_program = false;
    } catch (...) { impl_->loading_asb_program = false; throw; }
    return result;
}
IetDocument Runtime::read_iet_resource(std::string_view path) {
    if (impl_->running) throw std::logic_error("IET resource reading during execution is unsupported");
    impl_->running = true; impl_->reading_script_resource = true;
    try {
        const auto key = impl_->magic_paths.resolve(path);
        auto bytes = key ? read_resource_file(*impl_->resources, *key) : std::nullopt;
        if (!bytes) throw std::runtime_error("IET resource not found in explicit mounts: " + std::string(path));
        auto document = impl_->decode_iet_program(*bytes, *key);
        impl_->running = false; impl_->reading_script_resource = false;
        return document;
    } catch (...) { impl_->running = false; impl_->reading_script_resource = false; throw; }
}
IetResourceInfo Runtime::register_iet_program(std::string id, std::string_view path) {
    if (impl_->loading_asb_program) throw std::logic_error("nested script registration during loading is unsupported");
    auto document = read_iet_resource(path);
    for (const auto& block : document.blocks)
        if (block.name == "lua")
            throw std::invalid_argument("IET loader-time lua requires load_iet_program: " + document.source);
    IetResourceInfo result{std::move(document.source), document.blocks.size(),
                           std::move(document.record_offsets), document.labels};
    impl_->script.register_program(std::move(id), std::move(document.blocks), std::move(document.labels));
    impl_->publish_iet_warnings(document.warnings, result.source);
    return result;
}
IetResourceInfo Runtime::load_iet_program(std::string id, std::string_view path) {
    if (impl_->loading_asb_program) throw std::logic_error("nested script loading is unsupported");
    auto document = read_iet_resource(path);
    std::vector<std::pair<std::size_t, std::string>> bodies;
    for (std::size_t index = 0; index < document.blocks.size(); ++index) {
        auto& block = document.blocks[index];
        if (block.name != "lua") continue;
        auto body = block.parameters.try_emplace("script", "").first;
        bodies.emplace_back(index, std::move(body->second));
        body->second.clear();
        block.loader_lua_complete = true;
    }
    impl_->script.check_program(id, document.blocks, document.labels);
    IetResourceInfo result{std::move(document.source), document.blocks.size(),
                           std::move(document.record_offsets), document.labels, bodies.size(), 0};
    const auto chunk_name = "@" + result.source;
    impl_->loading_asb_program = true;
    try {
        for (const auto& body : bodies) {
            bool compiled = false;
            try { impl_->execute(body.second, chunk_name.c_str(), &compiled, false,
                document.blocks.at(body.first).string_charset); }
            catch (const std::runtime_error& error) {
                ++result.lua_failures;
                const auto line = std::to_string(document.blocks[body.first].line);
                const auto detail = std::string_view(error.what()).substr(0, 2000);
                const auto message = "line " + line + ": " + std::string(detail);
                impl_->record(compiled ? "iet_lua_runtime_error" : "iet_lua_compile_error", result.source, message);
                impl_->write_host_log(1, result.source + "(" + line + "): [Lua] " + std::string(detail));
            }
        }
        impl_->script.register_program(std::move(id), std::move(document.blocks), std::move(document.labels));
        impl_->publish_iet_warnings(document.warnings, result.source);
        impl_->loading_asb_program = false;
    } catch (...) { impl_->loading_asb_program = false; throw; }
    return result;
}
RgbaImage Runtime::read_png_resource(std::string_view path, ImageLimits limits) {
    if (impl_->running) throw std::logic_error("PNG resource reading during execution is unsupported");
    impl_->running = true; impl_->reading_script_resource = true;
    try {
        const auto key = impl_->magic_paths.resolve(path);
        auto bytes = key ? impl_->resources->read(*key) : std::nullopt;
        if (!bytes) throw std::runtime_error("PNG resource not found in explicit mounts: " + std::string(path));
        auto image = decode_png_rgba(*bytes, limits);
        impl_->running = false; impl_->reading_script_resource = false;
        return image;
    } catch (...) { impl_->running = false; impl_->reading_script_resource = false; throw; }
}
RgbaImage Runtime::read_image_resource(std::string_view path, ImageLoadLimits limits) {
    impl_->require_input_mutation();
    if (impl_->reading_script_resource) throw std::logic_error("image resource reading cannot reenter");
    impl_->running = true; impl_->reading_script_resource = true;
    try {
        const auto key = impl_->magic_paths.resolve(path);
        if (!key) throw std::runtime_error("image alias is not registered");
        ImageLoader loader(*impl_->resources, limits);
        auto image = loader.load(*key);
        if (!image) throw std::runtime_error("image not found in explicit mounts: " + std::string(path));
        impl_->running = false; impl_->reading_script_resource = false;
        return std::move(image->image);
    } catch (...) { impl_->running = false; impl_->reading_script_resource = false; throw; }
}
InputSettings Runtime::input_settings() const {
    impl_->require_input_owner();
    return impl_->input_controller.settings();
}
void Runtime::set_input_ratio(float ratio) {
    impl_->require_input_mutation();
    impl_->input_controller.set_ratio(ratio);
}
void Runtime::set_input_anchor(Point anchor) {
    impl_->require_input_mutation();
    impl_->input_controller.set_anchor(anchor);
}
void Runtime::report_mouse_position(RawLayerPoint raw) {
    impl_->require_input_mutation();
    impl_->input_controller.report_mouse_position(raw);
    impl_->touch_release = {};
}
void Runtime::set_touch_keys(const std::set<std::int32_t>& keys) {
    impl_->require_input_mutation();
    impl_->key_input.set_touch_keys(keys);
}
bool Runtime::touches_began(std::int32_t id, Point point, std::uint64_t milliseconds) {
    impl_->require_input_mutation();
    if (impl_->script.dialog_active()) return false;
    const auto accepted = impl_->input_controller.touches_began(id, point, milliseconds);
    impl_->touch_release = {};
    impl_->key_input_used = impl_->key_input_used || accepted;
    return accepted;
}
void Runtime::touches_moved(std::int32_t id, Point point, std::uint64_t milliseconds) {
    impl_->require_input_mutation();
    if (impl_->script.dialog_active()) return;
    impl_->input_controller.touches_moved(id, point, milliseconds);
}
void Runtime::touches_ended(std::int32_t id, Point point, std::uint64_t milliseconds) {
    impl_->require_input_mutation();
    if (impl_->script.dialog_active()) return;
    impl_->input_controller.touches_ended(id, point, milliseconds);
}
void Runtime::cancel_touches(std::uint64_t milliseconds) {
    impl_->require_input_mutation();
    impl_->input_controller.cancel_touches(milliseconds);
    impl_->touch_release = {};
    impl_->key_input_used = true;
}
void Runtime::advance_input_frame(std::uint64_t milliseconds) {
    impl_->require_input_mutation();
    impl_->input_controller.advance(milliseconds);
    if (impl_->key_input_used) {
        impl_->key_input.advance();
        impl_->advance_touch_release();
    }
    impl_->key_input_phase_ready = true;
    for (auto& entry : impl_->key_overrides) entry &= ~std::uint64_t(0x3f);
}
bool Runtime::report_key_press(std::int32_t key, bool pressed) {
    impl_->require_input_mutation();
    if (impl_->script.dialog_active()) return false;
    const bool accepted = impl_->key_input.report_press(key, pressed);
    if (accepted) impl_->revoke_touch_release();
    impl_->key_input_used = impl_->key_input_used || accepted;
    return accepted;
}
bool Runtime::report_key_push(std::int32_t key) {
    impl_->require_input_mutation();
    if (impl_->script.dialog_active()) return false;
    const bool accepted = impl_->key_input.report_push(key);
    if (accepted) impl_->revoke_touch_release();
    impl_->key_input_used = impl_->key_input_used || accepted;
    return accepted;
}
bool Runtime::cancel_key_press(std::int32_t key) {
    impl_->require_input_mutation();
    const bool accepted = impl_->key_input.cancel_press(key);
    if (accepted) impl_->revoke_touch_release();
    impl_->key_input_used = impl_->key_input_used || accepted;
    return accepted;
}
std::optional<key_events::PumpResult> Runtime::pump_key_events() {
    impl_->require_input_mutation();
    if (impl_->reading_script_resource)
        throw std::logic_error("key event polling during resource reading is unsupported");
    if (!impl_->script.started() || (impl_->script.status() != 0 && impl_->script.status() != 1
                                   && impl_->script.status() != 3))
        return std::nullopt;
    if (impl_->script.status() == 3 && impl_->debug_skip_target) return std::nullopt;
    return impl_->consume_raw_keys();
}
key_events::KeyEventRegistrySnapshot Runtime::key_event_registry() const {
    return impl_->key_events.snapshot();
}
void Runtime::restore_key_event_registry(const key_events::KeyEventRegistrySnapshot& snapshot) {
    impl_->require_input_mutation();
    if (impl_->reading_script_resource)
        throw std::logic_error("key event restoration during resource reading is unsupported");
    impl_->key_events.restore(snapshot);
}
WindowNotificationResult Runtime::notify_window_action(WindowAction action) {
    SlotExecution execution(*this);
    impl_->require_input_owner();
    if (impl_->window_notification_profile != WindowNotificationProfile::windows_x64_rev3139
        || impl_->running || impl_->reading_script_resource || impl_->loading_asb_program
        || impl_->audio_loading || impl_->editing_layer_state || !impl_->script.started()
        || impl_->debug_skip_target
        || impl_->avoid_active
        || impl_->hide_previous_status || impl_->project_message_hidden
        || impl_->deferred_layer_events.size() || impl_->text_layers.actual_timeline().stats().tweens)
        return WindowNotificationResult::unsupported;
    const auto status = impl_->script.status();
    if (status != 0 && status != 1 && status != 3 && status != 4)
        return WindowNotificationResult::unsupported;
    class Dispatcher final : public key_events::EventDispatcher {
    public:
        Dispatcher(Impl& owner, WindowAction action) : owner_(owner), action_(action) {}
        bool dispatch_event(const ScriptTag& block) override {
            owner_.variables.set("s.status.windowbutton", static_cast<std::int32_t>(action_));
            return owner_.dispatch_mode_event(block);
        }
    private:
        Impl& owner_;
        WindowAction action_;
    } dispatcher(*impl_, action);
    return impl_->window_events.consume(action, dispatcher);
}
SurfaceCache::Image Runtime::surface_image(std::string_view path) {
    impl_->require_surface_owner();
    const auto key = impl_->magic_paths.resolve(path);
    return key && impl_->surfaces ? impl_->surfaces->find(*key) : nullptr;
}
SurfaceStats Runtime::surface_stats() const {
    impl_->require_surface_owner();
    return impl_->surfaces ? impl_->surfaces->stats() : SurfaceStats{};
}
SurfaceDiagnostics Runtime::surface_diagnostics() const {
    impl_->require_surface_owner();
    if (impl_->surfaces) return impl_->surfaces->diagnostics();
    SurfaceDiagnostics diagnostics;
    diagnostics.limits = impl_->surface_limits;
    return diagnostics;
}
LayerPublicationStatus Runtime::layer_publication_status() const {
    impl_->require_input_owner();
    return {impl_->buffered_layers(), impl_->layer_publication_pending, impl_->editing_layer_state,
            impl_->scene_transition.has_value(), impl_->deferred_layer_events.size(),
            impl_->deferred_layer_events.replaying()};
}
std::optional<FontGlyph> Runtime::font_glyph(const FontKey& key) const {
    impl_->require_font_owner();
    return impl_->font_cache.find(key);
}
FontCacheStats Runtime::font_cache_stats() const {
    impl_->require_font_owner();
    return impl_->font_cache.stats();
}
FontRestoreResult Runtime::restore_font_cache(std::string_view prefix) {
    impl_->require_font_owner();
    if (impl_->running || impl_->loading_asb_program)
        throw std::logic_error("external font restore during execution/loading is unsupported");
    // This owner-side provider can otherwise appear idle to window ingress.
    const bool previous = impl_->reading_script_resource;
    impl_->reading_script_resource = true;
    struct Reset { bool& value; bool previous; ~Reset() { value = previous; } } reset{impl_->reading_script_resource, previous};
    return impl_->restore_font(prefix);
}
std::size_t Runtime::pump_surface_results() {
    impl_->require_surface_owner();
    if (impl_->running || impl_->loading_asb_program || impl_->reading_script_resource)
        throw std::logic_error("external Surface publication during execution/loading is unsupported");
    if (!impl_->surfaces) return 0;
    // Candidate retries can call the resource provider during this owner pump.
    impl_->running = true; impl_->reading_script_resource = true;
    try {
        const auto published = impl_->surfaces->pump_results();
        impl_->running = false; impl_->reading_script_resource = false;
        return published;
    } catch (...) {
        impl_->running = false; impl_->reading_script_resource = false;
        throw;
    }
}
bool Runtime::wait_for_surface_results(std::chrono::milliseconds timeout) {
    impl_->require_surface_owner();
    if (impl_->running || impl_->loading_asb_program)
        throw std::logic_error("external Surface wait during execution/loading is unsupported");
    if (timeout.count() < 0 || timeout > std::chrono::seconds(60))
        throw std::invalid_argument("Surface wait timeout must be between zero and 60 seconds");
    return impl_->surfaces && impl_->surfaces->wait_for_results(timeout);
}
std::vector<SurfaceFailure> Runtime::take_surface_failures() {
    impl_->require_surface_owner();
    if (impl_->running || impl_->loading_asb_program)
        throw std::logic_error("external Surface failure extraction during execution/loading is unsupported");
    return impl_->surfaces ? impl_->surfaces->take_failures() : std::vector<SurfaceFailure>{};
}
AudioMixResult Runtime::audio_mix(std::size_t frames) {
    impl_->require_audio_mutation();
    if (impl_->audio.output_open())
        throw std::logic_error("serial Runtime mixing is unavailable while an audio output is attached");
    return impl_->mix_media(frames);
}
AudioOutput Runtime::open_audio_output() {
    impl_->require_audio_mutation();
    if (impl_->video)
        throw std::logic_error("independent PCM output does not yet include the serial video audio backend");
    if (impl_->audio.output_open())
        throw std::logic_error("an audio output is already attached");
    impl_->apply_audio_system_variables();
    return impl_->audio.open_output(impl_->script_now);
}
void Runtime::close_audio_output() {
    impl_->require_audio_mutation();
    impl_->audio.close_output();
    if (impl_->video) impl_->video->close_audio_output();
}
MediaAudioOutput Runtime::open_media_audio_output() {
    impl_->require_audio_mutation();
    if (impl_->audio.output_open() || (impl_->video && impl_->video->audio_output_open()))
        throw std::logic_error("a media audio output is already attached");
    impl_->apply_audio_system_variables();
    auto audio = impl_->audio.open_output(impl_->script_now);
    auto video = impl_->video ? impl_->video->open_audio_output(VideoAudioMode::decode_on_consumer) : VideoAudioOutput{};
    return MediaAudioOutput(std::move(audio), std::move(video), bool(impl_->video));
}
void Runtime::prepare_media_audio() {
    impl_->require_audio_mutation();
    impl_->apply_audio_system_variables();
    if (impl_->video) impl_->video->prepare_audio_output();
}
void Runtime::advance_audio_fades(std::uint32_t now) {
    impl_->require_audio_mutation();
    if (impl_->reading_script_resource)
        throw std::logic_error("audio fade tick during script resource reading is unsupported");
    impl_->advance_sound_fades(now);
}
std::size_t Runtime::pending_audio_fades() const {
    impl_->require_audio_owner();
    return impl_->audio.fades()->pending() + impl_->audio.pending_play_fades();
}
std::vector<AudioHandle> Runtime::pump_audio_completions() {
    impl_->require_audio_mutation();
    return impl_->pump_sound_completions();
}
std::optional<AudioHandle> Runtime::audio_handle(std::string_view id) const {
    impl_->require_audio_owner();
    Impl::validate_sound_id(id, false);
    return impl_->audio.handle(id);
}
std::optional<AudioHandle> Runtime::default_audio_handle() const {
    impl_->require_audio_owner();
    return impl_->audio.default_handle();
}
SoundInfo Runtime::audio_info(AudioHandle handle) const {
    impl_->require_audio_owner();
    return impl_->audio.info(handle);
}
std::optional<std::uint32_t> Runtime::audio_start_time(AudioHandle handle) const {
    impl_->require_audio_owner();
    return impl_->audio.start_time(handle);
}
AudioStats Runtime::audio_stats() const {
    impl_->require_audio_owner();
    return impl_->audio.stats();
}
std::optional<ScriptTag> Runtime::saved_seplay_tag(std::string_view id) const {
    impl_->require_audio_owner();
    Impl::validate_sound_id(id, !impl_->native_command_returns());
    return impl_->saved_seplay.get(id);
}
void Runtime::stop_audio(AudioHandle handle) {
    impl_->require_audio_mutation();
    impl_->audio.stop(handle);
    impl_->cancel_sound_finish(handle);
}
void Runtime::set_audio_gain(AudioHandle handle, std::int32_t gain) {
    impl_->require_audio_mutation();
    auto curves = impl_->audio.fades();
    impl_->audio.set_gain(handle, gain);
    curves->cancel(handle, AudioFadeParameter::gain);
}
void Runtime::set_audio_pan(AudioHandle handle, std::int32_t pan) {
    impl_->require_audio_mutation();
    auto curves = impl_->audio.fades();
    impl_->audio.set_pan(handle, pan);
    curves->cancel(handle, AudioFadeParameter::pan);
}
AudioCheckpoint Runtime::checkpoint_audio_state() const {
    impl_->require_audio_mutation();
    impl_->require_no_sound_finish_checkpoint();
    if (impl_->reading_script_resource)
        throw std::logic_error("audio checkpoint during script resource reading is unsupported");
    return impl_->audio.export_checkpoint();
}
void Runtime::restore_audio_state(const AudioCheckpoint& checkpoint) {
    impl_->require_audio_mutation();
    impl_->require_no_sound_finish_checkpoint();
    if (impl_->reading_script_resource)
        throw std::logic_error("audio restoration during script resource reading is unsupported");
    impl_->audio.restore_checkpoint(checkpoint);
}
void Runtime::start_script(std::string_view id) {
    if (impl_->exec_menu_transition) throw std::logic_error("pending exec menu owns script continuation");
    if (impl_->backlog_previous_status) throw std::logic_error("active backlog menu owns script continuation");
    if (impl_->running) throw std::logic_error("script start during execution is unsupported");
    if (impl_->avoid_active)
        throw std::logic_error("script restart during operational avoid is unsupported");
    if (impl_->hide_uses_alpha && (impl_->hide_previous_status || impl_->project_message_hidden))
        throw std::logic_error("script restart during an owned alpha hide view is unsupported");
    auto drag_restore = impl_->prepare_temporary_drag_restore();
    impl_->precheck_temporary_drag(drag_restore);
    if (!impl_->script.restart(id, impl_->commands, impl_->variables)) throw std::invalid_argument("unknown registered script program");
    impl_->commands.clear(); impl_->click_waiting = false;
    impl_->revoke_touch_release();
    if (impl_->hide_previous_status) impl_->input_controller.set_use_touch_hold(impl_->hide_touch_hold);
    impl_->hide_previous_status.reset(); impl_->project_message_hidden = false;
    impl_->hide_uses_alpha = false; impl_->hide_text_activity.reset();
    impl_->commit_temporary_drag_restore(std::move(drag_restore));
    impl_->deferred_layer_events.clear();
}
void Runtime::start_boot_script(std::string_view id) {
    impl_->require_input_mutation();
    std::string boot(id);
    start_script(boot);
    impl_->startup_boot_program.swap(boot);
}
ScriptStepResult Runtime::step_script(std::uint32_t now, bool decision, std::size_t budget) {
    SlotExecution execution(*this);
    impl_->require_audio_owner();
    if (impl_->running) throw std::logic_error("Runtime execution is not reentrant");
    if (impl_->hide_previous_status || impl_->project_message_hidden)
        throw std::logic_error("owned hide view requires step_script_frame");
    if (impl_->avoid_active)
        throw std::logic_error("operational avoid requires step_script_frame");
    if (budget < 1 || budget > 4096) throw std::invalid_argument("script step budget must be from 1 to 4096");
    impl_->script_now = now; impl_->script_decision = decision;
    impl_->external_operation(impl_->script_trampoline, nullptr, budget);
    const auto status = impl_->script.status();
    return {impl_->script_consumed, status == 1 || status == 3 || status == 4 || impl_->script.dialog_active() || impl_->script.fullscreen_video_active()
                || impl_->script.scene_transition_active(), status == 15,
            status == 0 && impl_->script_consumed == budget};
}
ScriptStepResult Runtime::step_script_from_input(std::uint32_t now, std::size_t budget) {
    SlotExecution execution(*this);
    impl_->require_input_mutation();
    if (budget < 1 || budget > 4096) throw std::invalid_argument("script step budget must be from 1 to 4096");
    const auto status = impl_->script.status();
    if (impl_->script.dialog_active()) return step_script(now, false, budget);
    if (status != 0 && status != 1 && status != 3 && status != 4
        && !impl_->script.scene_transition_active() && !impl_->script.fullscreen_video_active())
        throw std::logic_error("configured input step requires running, click-wait, Stop or timed-wait status");
    impl_->script.validate_step_clock(now);
    impl_->prepare_key_input_phase();
    try {
        impl_->consume_control_input();
        if (!impl_->automode_exit_requested() && !impl_->script.fullscreen_video_active()
            && impl_->check_configured_menus()) {
            impl_->key_input_phase_ready = false;
            return {0, true, false, false};
        }
        const ConfiguredRawKeyQuery raw = [this](std::int32_t key, KeyQuery query) {
            return impl_->effective_key(key, query);
        };
        const bool decision = (impl_->script.status() == 1 || impl_->script.scene_transition_active()
            || impl_->script.fullscreen_video_active())
            && impl_->key_configuration.is_decide(0, raw);
        return step_script(now, decision, budget);
    } catch (...) { impl_->key_input_phase_ready = false; throw; }
}
ScriptFrameResult Runtime::step_script_frame(std::uint32_t now, std::size_t budget, std::size_t simulated_pcm_frames) {
    SlotExecution execution(*this);
    impl_->require_input_mutation();
    impl_->require_audio_owner();
    if (budget < 1 || budget > 4096) throw std::invalid_argument("script frame budget must be from 1 to 4096");
    if (simulated_pcm_frames > impl_->audio_limits.output_sample_rate)
        throw std::invalid_argument("simulated frame PCM must not exceed one output second");
    if (simulated_pcm_frames && impl_->audio.output_open())
        throw std::logic_error("simulated PCM is unavailable while an audio output is attached");
    impl_->script.validate_step_clock(now);
    const auto initial_status = impl_->script.status();
    if (initial_status != 0 && initial_status != 1 && initial_status != 3 && initial_status != 4 && initial_status != 15
        && !impl_->script.scene_transition_active()
        && !impl_->script.dialog_active()
        && !impl_->script.fullscreen_video_active()
        && !(initial_status == 5 && impl_->hide_previous_status)
        && !(initial_status == 6 && impl_->backlog_previous_status))
        throw std::logic_error("script frame requires an owned running, waiting or finished state");
    impl_->script_now = now; impl_->script_frame = true; impl_->script_frame_stopped = false;
    impl_->script_frame_pcm_frames = simulated_pcm_frames;
    impl_->script_frame_avoided = false;
    impl_->external_operation(impl_->script_trampoline, nullptr, budget);
    const auto status = impl_->script.status();
    return {{impl_->script_consumed, status == 1 || status == 3 || status == 4 || status == 5 || status == 6
                || impl_->script.scene_transition_active() || impl_->script.dialog_active()
                || impl_->script.fullscreen_video_active() || impl_->script_frame_avoided,
             status == 15 && !impl_->script_frame_avoided,
             !impl_->script_frame_stopped && !impl_->script_frame_avoided
                && status == 0 && impl_->script_consumed == budget},
             impl_->script_frame_stopped, impl_->script_frame_avoided};
}
std::set<std::int32_t> Runtime::configured_keys(std::int32_t role) const {
    return impl_->key_configuration.bindings(role);
}
AvoidConfigurationState Runtime::avoid_configuration() const {
    impl_->require_input_owner();
    return impl_->avoid.configuration();
}
bool Runtime::avoid_active() const {
    impl_->require_input_owner();
    return impl_->avoid_active;
}
ScriptPosition Runtime::script_position() const { return impl_->script.position(); }
ScriptStackSnapshot Runtime::inspect_script_stack() const { return impl_->script.inspect_stack(impl_->commands); }
void Runtime::set_script_position(std::optional<std::string_view> file, std::optional<std::size_t> index) {
    if (impl_->avoid_active)
        throw std::logic_error("script position mutation during operational avoid is unsupported");
    if (impl_->running || impl_->loading_asb_program)
        throw std::logic_error("external script position update during execution/loading is unsupported");
    impl_->script.set_position(file, index);
}
std::int32_t Runtime::script_status() const noexcept { return impl_->script.status(); }
__attribute__((visibility("hidden"))) bool Runtime::window_frame_may_repeat() const noexcept {
    const auto& state=*impl_;
    return state.script.started() && state.script.status()==1 && !state.bows_transition_rollback
        && !state.bows_transition_completed && !state.scene_transition
        && !state.script.scene_transition_active() && !state.script.dialog_active()
        && !state.has_fullscreen_video() && state.video_layers.empty() && state.layer_timeline.size()==0;
}
bool Runtime::scene_transition_active() const noexcept { return impl_->script.scene_transition_active(); }
std::optional<DialogModalRequest> Runtime::pending_dialog() const {
    impl_->require_input_owner();
    return impl_->modal_dialog.pending();
}
bool Runtime::complete_dialog(DialogModalToken token) {
    impl_->require_input_mutation();
    const auto request = impl_->modal_dialog.pending();
    if (!request || request->token != token) return false;
    if (request->varname || request->textfield || request->textfieldsize)
        throw std::logic_error("input/result dialog requires an explicit modal result");
    if (!impl_->script.dialog_active())
        throw std::logic_error("modal dialog lost its owned script state");
    // Drain serial input before publication; the embedding also clears its raw
    // Host snapshot so the dialog's confirmation cannot enter the game.
    impl_->drain_view_input();
    if (!impl_->modal_dialog.complete(token))
        throw std::logic_error("modal dialog token changed during completion");
    impl_->script.finish_dialog();
    // This is an actual owned recovery point. Dispatch snapshots through the
    // protected Lua boundary; handler commands wait for the next script frame.
    impl_->external_event(impl_->deferred_replay_trampoline);
    return true;
}
bool Runtime::complete_dialog(DialogModalToken token, DialogModalResult result) {
    impl_->require_input_mutation();
    // A valid cancelled edit retains the established writeback contract. An
    // invalid draft may still be dismissed, preserving the old text variable.
    bool discard_draft = false;
    std::optional<DialogModalCompletion> completion;
    try {
        completion = impl_->modal_dialog.prepare_completion(token, result);
    } catch (const std::invalid_argument&) {
        const auto pending = impl_->modal_dialog.pending();
        if (result.confirmed || !pending || pending->token != token || !pending->textfield) throw;
        discard_draft = true;
    } catch (const std::length_error&) {
        const auto pending = impl_->modal_dialog.pending();
        if (result.confirmed || !pending || pending->token != token || !pending->textfield) throw;
        discard_draft = true;
    }
    if (discard_draft) {
        result.text.clear();
        completion = impl_->modal_dialog.prepare_completion(token, result);
    }
    if (!completion) return false;
    if (!impl_->script.dialog_active())
        throw std::logic_error("modal dialog lost its owned script state");
    auto variables = impl_->variables;
    if (completion->varname && !completion->varname->empty())
        variables.set(*completion->varname, completion->result);
    if (!discard_draft && completion->textfield && !completion->textfield->empty()) {
        // The dialog service validates and bounds its UTF8 producer. Store the
        // engine-owned byte result, preserving the standard Lua library domain.
        try {
            auto text = engine_from_utf8(impl_->script_charset, completion->text, {16 * 1024, 16 * 1024});
            variables.set_bytes(*completion->textfield, std::move(text));
        } catch (const Cp932InputError&) {
            if (result.confirmed) throw;
            result.text.clear();
        }
    }
    impl_->drain_view_input();
    if (!impl_->modal_dialog.complete(token, std::move(result)))
        throw std::logic_error("modal dialog token changed during completion");
    impl_->variables = std::move(variables);
    impl_->script.finish_dialog();
    impl_->external_event(impl_->deferred_replay_trampoline);
    return true;
}
void Runtime::set_script_status(std::int32_t status) {
    if (impl_->exec_menu_transition) throw std::logic_error("pending exec menu owns script status");
    if (impl_->backlog_previous_status && impl_->script.status()==6)
        throw std::logic_error("active backlog menu owns script status");
    if (impl_->avoid_active)
        throw std::logic_error("script status mutation during operational avoid is unsupported");
    if (impl_->running || impl_->loading_asb_program)
        throw std::logic_error("external script status update during execution or ASB loading is unsupported");
    impl_->script.set_status(status);
    impl_->click_waiting = impl_->script.status() == 1;
    if (impl_->script.status() == 15 && impl_->variable_persistence)
        impl_->variable_persistence->save(impl_->variables, impl_->read_tracking, true);
}
VariableCommit Runtime::save_persistent_variables(bool force) {
    impl_->require_input_owner();
    if (impl_->running || impl_->loading_asb_program || impl_->reading_script_resource)
        throw std::logic_error("external persistent variable save during execution/loading is unsupported");
    if (!impl_->variable_persistence)
        throw std::logic_error("persistent variable save requires an explicit owned store");
    return impl_->variable_persistence->save(impl_->variables, impl_->read_tracking, force);
}
bool Runtime::load_persistent_variables() {
    impl_->require_input_owner();
    if (impl_->running || impl_->loading_asb_program || impl_->reading_script_resource)
        throw std::logic_error("external persistent variable load during execution/loading is unsupported");
    if (!impl_->variable_persistence)
        throw std::logic_error("persistent variable load requires an explicit owned store");
    return impl_->variable_persistence->load(impl_->variables, impl_->read_tracking);
}
const std::vector<std::string>& Runtime::protected_native_persistence_files() const noexcept {
    static const std::vector<std::string> empty;
    return impl_->variable_persistence ? impl_->variable_persistence->protected_native_files() : empty;
}
bool Runtime::global_variables_dirty() const noexcept { return impl_->variables.global_dirty(); }
std::optional<std::uint32_t> Runtime::script_deadline() const noexcept { return impl_->script.deadline(); }
std::optional<std::uint32_t> Runtime::script_clock() const noexcept {
    return impl_->script_clock_recorded ? std::optional<std::uint32_t>(impl_->script_now) : std::nullopt;
}
RuntimeScriptCheckpoint Runtime::checkpoint_script_state() const {
    impl_->require_audio_owner();
    impl_->require_no_view_checkpoint();
    if (impl_->key_input_used)
        throw std::logic_error("script checkpoint with an owned key input bank is unsupported");
    if (impl_->running || impl_->reading_script_resource || impl_->loading_asb_program || impl_->audio_loading)
        throw std::logic_error("script checkpoint during execution/loading is unsupported");
    if (impl_->text_layers.actual_timeline().stats().glyphs || impl_->text_layers.has_layout_state() || impl_->has_owned_layer_state())
        throw std::logic_error("Runtime script checkpoint with owned text or layers is unsupported");
    auto data = std::make_shared<RuntimeScriptCheckpoint::Data>();
    data->owner = impl_->checkpoint_owner;
    data->script = impl_->script.export_checkpoint(impl_->commands, impl_->variables);
    data->variables = impl_->variables;
    data->click_waiting = impl_->click_waiting;
    data->debug_skip_target = impl_->debug_skip_target;
    data->skip = impl_->skip;
    data->automode = impl_->automode;
    data->autosave = impl_->autosave;
    data->backlog_menu_allowed = impl_->backlog.menu_allowed();
    data->mouse_autohide = impl_->mouse_command.autohide;
    data->hide_allowed = impl_->hide_allowed; data->rclick_allowed = impl_->rclick_allowed;
    RuntimeScriptCheckpoint result;
    result.data_ = std::move(data);
    return result;
}
void Runtime::restore_script_state(const RuntimeScriptCheckpoint& checkpoint) {
    restore_script_state_impl(checkpoint, nullptr);
}
void Runtime::restore_script_state(const RuntimeScriptCheckpoint& checkpoint,
                                   const std::vector<std::optional<ScriptTag>>& anchors) {
    restore_script_state_impl(checkpoint, &anchors);
}
void Runtime::restore_script_state_impl(const RuntimeScriptCheckpoint& checkpoint,
                                        const std::vector<std::optional<ScriptTag>>* anchors) {
    impl_->require_audio_owner();
    impl_->require_no_view_checkpoint();
    if (impl_->key_input_used)
        throw std::logic_error("script restoration with an owned key input bank is unsupported");
    if (impl_->running || impl_->reading_script_resource || impl_->loading_asb_program || impl_->audio_loading)
        throw std::logic_error("script checkpoint restoration during execution/loading is unsupported");
    if (impl_->text_layers.actual_timeline().stats().glyphs || impl_->text_layers.has_layout_state() || impl_->has_owned_layer_state())
        throw std::logic_error("Runtime script restoration with owned text or layers is unsupported");
    if (!checkpoint.data_ || checkpoint.data_->owner != impl_->checkpoint_owner)
        throw std::invalid_argument("script checkpoint belongs to a different or expired Runtime");
    Impl::StagedScriptState staged(*impl_, *checkpoint.data_);
    if (anchors) {
        const auto& original = checkpoint.data_->script;
        if (!original.started)
            throw std::invalid_argument("anchored script restoration requires a started project context");
        if (anchors->size() != original.callers.size() + 1)
            throw std::invalid_argument("script resume requires one anchor per caller and live frame");

        std::size_t payload = 0;
        const auto preflight = [&](const ScriptCheckpointFrame& frame, const std::optional<ScriptTag>& anchor) {
            if (frame.status != 0 || frame.deadline || frame.sound_wait)
                throw std::invalid_argument("script resume supports only running frames without wait producers");
            if (frame.index > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()))
                throw std::out_of_range("script resume index exceeds signed int32 ingress");
            const auto charge = [&](std::size_t bytes) {
                if (bytes > ScriptScheduler::maximum_checkpoint_bytes - payload)
                    throw std::length_error("script resume anchors exceed the project payload budget");
                payload += bytes;
            };
            charge(frame.file.size());
            if (anchor) charge(validate_tag(*anchor));
        };
        for (std::size_t i = 0; i < original.callers.size(); ++i)
            preflight(original.callers[i], (*anchors)[i]);
        preflight(original.live, anchors->back());

        std::vector<ScriptResumeFrame> frames;
        frames.reserve(anchors->size());
        for (std::size_t i = 0; i < original.callers.size(); ++i) {
            const auto& caller = original.callers[i];
            frames.push_back({caller.file, static_cast<std::int32_t>(caller.index), (*anchors)[i]});
        }
        frames.push_back({original.live.file, static_cast<std::int32_t>(original.live.index), anchors->back()});
        const auto plan = resolve_script_resume(impl_->script, frames);
        // This copy preserves all original tokens, FIFOs, waits, depths and clock.
        auto resolved = original;
        for (std::size_t i = 0; i < resolved.callers.size(); ++i)
            resolved.callers[i].index = plan.frames[i].position.index;
        resolved.live.index = plan.frames.back().position.index;
        staged.script.restore_checkpoint(resolved, staged.commands, staged.variables);
    }
    impl_->publish_script_state(staged, *checkpoint.data_);
}
RuntimePlaybackCheckpoint Runtime::checkpoint_playback_state() const {
    auto data = std::make_shared<RuntimePlaybackCheckpoint::Data>();
    data->script = checkpoint_script_state();
    auto curves = impl_->audio.fades();
    data->audio = checkpoint_audio_state();
    data->random = impl_->random_generator;
    data->fades = *curves;
    RuntimePlaybackCheckpoint result;
    result.data_ = std::move(data);
    return result;
}
void Runtime::restore_playback_state(const RuntimePlaybackCheckpoint& checkpoint) {
    impl_->require_audio_mutation();
    impl_->require_no_sound_finish_checkpoint();
    impl_->require_no_view_checkpoint();
    if (impl_->text_layers.actual_timeline().stats().glyphs || impl_->text_layers.has_layout_state() || impl_->has_owned_layer_state())
        throw std::logic_error("Runtime playback restoration with owned text or layers is unsupported");
    if (impl_->reading_script_resource)
        throw std::logic_error("playback restoration during script resource reading is unsupported");
    if (!checkpoint.data_ || !checkpoint.data_->script.data_
        || checkpoint.data_->script.data_->owner != impl_->checkpoint_owner)
        throw std::invalid_argument("playback checkpoint belongs to a different or expired Runtime");
    const auto& incoming = *checkpoint.data_->script.data_;
    Impl::StagedScriptState staged(*impl_, incoming);
    auto staged_fades = checkpoint.data_->fades;
    // Audio restore stages its own allocations. After its first publication,
    // only nonthrowing script moves remain, so this joint restore is atomic.
    impl_->audio.restore_checkpoint(checkpoint.data_->audio);
    impl_->publish_script_state(staged, incoming);
    static_assert(std::is_nothrow_copy_assignable_v<RandomGenerator>);
    impl_->random_generator = checkpoint.data_->random;
    static_assert(std::is_nothrow_move_assignable_v<AudioFades>);
    *impl_->audio.fades() = std::move(staged_fades);
}
void Runtime::set_variable(std::string_view name, ScriptValue value, VariableTarget target) {
    if(impl_->slot_reconstruction)throw std::logic_error("variable mutation during joint preparation is unsupported");
    impl_->variables.set(name, std::move(value), target);
}
std::optional<ScriptValue> Runtime::peek_variable(std::string_view name) const { return impl_->variables.peek(name); }
void Runtime::push_variable_scope() {
    if(impl_->slot_reconstruction)throw std::logic_error("scope mutation during joint preparation is unsupported");
    if (impl_->script.call_depth()) throw std::logic_error("script call stack owns local variable scopes");
    impl_->variables.push_scope();
}
void Runtime::pop_variable_scope() {
    if(impl_->slot_reconstruction)throw std::logic_error("scope mutation during joint preparation is unsupported");
    if (impl_->script.call_depth()) throw std::logic_error("script call stack owns local variable scopes");
    impl_->variables.pop_scope();
}
std::size_t Runtime::variable_scope_depth() const noexcept { return impl_->variables.scope_depth(); }
void Runtime::write_log(std::int32_t level, std::string_view message) {
    SlotExecution execution(*this);impl_->write_host_log(level, message);
}
const std::deque<LogEntry>& Runtime::logs() const noexcept { return impl_->log_buffer.entries(); }
std::size_t Runtime::dropped_logs() const noexcept { return impl_->log_buffer.dropped(); }
void Runtime::clear_logs() noexcept { impl_->log_buffer.clear(); }
bool Runtime::dispatch_event(const EventRecord& event) {
    SlotExecution execution(*this);
    impl_->external_event(impl_->event_dispatch_trampoline, &event); return impl_->event_result;
}
void Runtime::enqueue_event(const EventRecord& event) {
    if (impl_->slot_reconstruction) throw std::logic_error("event ingress during slot reconstruction is unsupported");
    impl_->events.push(event);
}
std::size_t Runtime::pump_events(std::size_t budget) {
    SlotExecution execution(*this);
    if (impl_->running) throw std::logic_error("Runtime execution is not reentrant");
    if (budget < 1 || budget > 4096) throw std::invalid_argument("event pump budget must be from 1 to 4096");
    impl_->event_budget = budget;
    impl_->external_event(impl_->event_pump_trampoline); return impl_->events_processed;
}
std::size_t Runtime::pending_events() const noexcept { return impl_->events.size(); }
void Runtime::clear_events() {
    if (impl_->slot_reconstruction) throw std::logic_error("event clearing during slot reconstruction is unsupported");
    impl_->events.clear();
}
void Runtime::notify_frame() {
    SlotExecution execution(*this);
    impl_->external_event(impl_->frame_trampoline);
}
void Runtime::set_click_waiting(bool waiting) {
    SlotExecution execution(*this);
    if (impl_->running) throw std::logic_error("Runtime execution is not reentrant");
    if (impl_->script.started() && impl_->script.status() != 15)
        throw std::logic_error("active script owns click-wait notifications");
    impl_->pending_wait = waiting; impl_->external_event(impl_->wait_trampoline);
}
void Runtime::notify_debug_skip_out() {
    SlotExecution execution(*this); impl_->external_event(impl_->skip_trampoline); }
void Runtime::notify_before_save(std::string_view file) {
    SlotExecution execution(*this);
    impl_->require_input_owner();
    if (impl_->running || impl_->loading_asb_program)
        throw std::logic_error("external file notification during execution/loading is unsupported");
    if (file.empty()) return;
    if (file.size() > 16384) throw std::length_error("file notification exceeds value budget");
    const EventRecord event{"", {{"file", std::string(file)}}};
    impl_->external_event(impl_->notification_trampolines[0], &event);
}
void Runtime::notify_after_load(std::string_view file) {
    SlotExecution execution(*this);
    impl_->require_input_owner();
    if (impl_->running || impl_->loading_asb_program)
        throw std::logic_error("external file notification during execution/loading is unsupported");
    if (file.size() > 16384) throw std::length_error("file notification exceeds value budget");
    const EventRecord event{"", {{"file", std::string(file)}}};
    impl_->external_event(impl_->notification_trampolines[1], &event);
}
void Runtime::notify_input_event(const std::map<std::string, std::string>& parameters) {
    SlotExecution execution(*this);
    impl_->require_input_owner();
    if (impl_->running || impl_->loading_asb_program)
        throw std::logic_error("external input notification during execution/loading is unsupported");
    const EventRecord event{"", parameters};
    impl_->external_event(impl_->notification_trampolines[2], &event);
}
const std::vector<ScriptDiagnostic>& Runtime::diagnostics() const noexcept { return impl_->diagnostics; }
const std::vector<ScriptDiagnostic>& Runtime::warnings() const noexcept { return impl_->command_warnings; }
std::size_t Runtime::dropped_warnings() const noexcept { return impl_->dropped_command_warnings; }
const std::optional<CommandObservation>& Runtime::last_command_observation() const noexcept {
    return impl_->last_command_observation;
}
std::optional<FreeTypeFontStats> Runtime::resource_font_stats() const {
    impl_->require_input_owner();
#ifdef SELENIS_FREETYPE
    if (impl_->resource_fonts) return impl_->resource_fonts->stats();
#endif
    return std::nullopt;
}
VideoServiceStats Runtime::video_stats() const {
    impl_->require_input_owner();
    return impl_->video ? impl_->video->stats() : VideoServiceStats{};
}
std::optional<VideoInfo> Runtime::video_info(std::string_view layer, bool pending) const {
    impl_->require_input_owner();
    (void)LayerPath::parse(layer);
    const auto& tree = pending || !impl_->buffered_layers() ? impl_->layers : impl_->current_layers;
    const auto found = tree.lookup(layer);
    if (!found) return std::nullopt;
    const auto track = impl_->video_layers.find(found->id);
    return track == impl_->video_layers.end() ? std::nullopt : std::optional<VideoInfo>(impl_->video->info(track->second));
}
std::optional<VideoInfo> Runtime::fullscreen_video_info() const {
    impl_->require_input_owner();
    if (impl_->platform_movie) return impl_->platform_movie->info();
    if (!impl_->fullscreen_video) return {};
    auto info = impl_->video->info(*impl_->fullscreen_video);
    info.media_time_us += impl_->resumed_movie_offset;
    if (info.metadata.duration_us) *info.metadata.duration_us += impl_->resumed_movie_offset;
    return info;
}
void Runtime::resize_video_viewport(unsigned width, unsigned height) {
    impl_->require_input_owner();
    if (impl_->fullscreen_video_presentation) impl_->fullscreen_video_presentation->resize(width, height);
}
SceneRasterCacheStats Runtime::scene_raster_cache_stats(bool pending) const {
    impl_->require_input_owner();
    const auto& cache = pending ? impl_->next_raster_cache : impl_->current_raster_cache;
    return cache ? cache->stats() : SceneRasterCacheStats{};
}
void Runtime::clear_scene_raster_cache() {
    impl_->require_input_mutation();
    if (impl_->current_raster_cache) impl_->current_raster_cache->clear();
    if (impl_->next_raster_cache) impl_->next_raster_cache->clear();
}
void Runtime::recover_gpu_frame() {
    clear_scene_raster_cache();
    if (auto& transition = impl_->scene_transition;
            transition && !transition->snapshot->pixels.content_available()) {
        auto [draw, snapshot] = impl_->prepare_transition_refresh(
            *transition, transition->alpha, transition->rule);
        transition->captured_frame = std::move(draw);
        transition->snapshot = std::move(snapshot);
    }
}
std::size_t Runtime::dropped_diagnostics() const noexcept { return impl_->dropped; }
void Runtime::clear_diagnostics() noexcept {
    impl_->diagnostics.clear(); impl_->dropped = 0;
    impl_->command_warnings.clear(); impl_->dropped_command_warnings = 0;
}
}
