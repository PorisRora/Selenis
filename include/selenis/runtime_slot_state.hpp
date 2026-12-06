// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "backlog.hpp"
#include "backlog_view.hpp"
#include "deferred_events.hpp"
#include "events.hpp"
#include "exec_commands.hpp"
#include "key_events.hpp"
#include "input.hpp"
#include "layer_event_registry.hpp"
#include "layer_transform.hpp"
#include "layer_property_owner.hpp"
#include "portable_audio_wire.hpp"
#include "portable_layer_tree.hpp"
#include "portable_layer_timeline.hpp"
#include "portable_random_wire.hpp"
#include "portable_script_wire.hpp"
#include "portable_slot.hpp"
#include "portable_text_wire.hpp"
#include "read_tracking.hpp"
#include "skip_commands.hpp"
#include "wt_commands.hpp"
#include <array>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {
// Actual registered content. Import registers these values directly and never
// runs loader-time Lua. The logical content must match script.programs exactly.
struct RuntimeSlotProgram {
    std::uint32_t id = 0;
    std::string registry_name;
    std::vector<ScriptTag> blocks;
    std::map<std::string, std::size_t> labels;
};
struct RuntimeSlotLayerInteraction {
    std::uint32_t threshold = 0;
    std::int32_t color_multiply = 0xffffff;
    std::array<float, 4> drag_area{};
    unsigned surface_width = 0, surface_height = 0;
    std::optional<std::uint8_t> filled_alpha;
    LayerTransformState transform;
};
struct RuntimeSlotMessagePresentation {
    SceneProperties properties;
    LayerTransformState transform;
};
struct RuntimeSlotLayerListeners {
    std::array<std::optional<OwnedLayerListener>, 6> callbacks;
    std::array<bool, 6> enabled{{true, true, true, true, true, true}};
    bool draggable = false;
    // Input edges, previous hit and active drag origins belong to the new input
    // baseline, not the archive. An active drag must be rejected by its owner.
};
struct RuntimeSlotGlyphConfiguration {
    bool enabled = false, rp_enabled = false, homing = false;
    std::string layer, rp_layer;
    std::int32_t left = 0, top = 0, rp_left = 0, rp_top = 0;
};
struct RuntimeSlotHistory {
    static constexpr std::uint32_t current_version=4;
    std::uint32_t version=current_version;
    std::vector<BacklogPage> pages; // Oldest first, including complete font stacks.
    bool write_enabled = false, include_font = false, menu_allowed = false;
    std::map<std::string, std::vector<ScriptTag>, std::less<>> pending;
    std::string message_layer, layer_name;
    bool message_layer_configured = false;
    std::map<std::string, std::string, std::less<>> icons;
    std::vector<std::string> hide_layers;
    BacklogViewOptions scroll_options;
    std::optional<PortableSceneNodeId> bound_root;
    TextPageGeometry template_geometry;
    FontStack template_fonts;
    // Layout/font service callbacks are supplied by the isolated embedding.
};
struct RuntimeSlotLayerTweenRecovery {
    std::uint64_t activity = 0; // The Timeline archive ID, never a live token.
    ScriptTag action;
    bool attempted = false;
};
enum class RuntimeSlotLayerBankPolicy : std::uint8_t { buffered = 0, current_only = 1 };
struct RuntimeSlotEmoteBank {
    std::string model_key, model_digest, state;
    std::vector<std::string> library_keys;
    std::uint32_t width = 0, height = 0, last_clock_ms = 0;
    std::uint64_t revision = 0;
    bool progress_enabled = true, published = false;
};
struct RuntimeSlotEmoteLayer {
    RuntimeSlotEmoteBank current;
    // Absent only when the two live layer banks share the same player.
    std::optional<RuntimeSlotEmoteBank> next;
};
struct RuntimeSlotExtras {
    static constexpr std::uint32_t current_version = 10;
    std::uint32_t version = current_version;
    // Bank 0=current, 1=next. Every key is the actual shared Scene archive ID.
    std::array<std::map<PortableSceneNodeId, RuntimeSlotLayerInteraction>, 2> interactions;
    std::map<PortableSceneNodeId, float> layer_fade_alpha;
    // Ordinary render style is owned only by the complete PortableScene node.
    std::array<std::map<PortableSceneNodeId, RuntimeSlotLayerListeners>, 2> layer_events;
    std::map<PortableSceneNodeId, PortableTextOwnerId> message_roots;
    std::map<PortableTextOwnerId, RuntimeSlotMessagePresentation> message_presentations;
    std::set<PortableSceneNodeId> forked_layer_states;
    bool layer_publication_pending = false;
    SkipCommandState skip;
    AutomodeCommandState automode;
    std::int32_t autosave_mode = 0, debug_skip_target = 0, mouse_autohide = 0;
    bool runtime_clock_recorded = false;
    InputSettings input_settings;
    InputTransformSettings input_transform;
    std::set<std::int32_t> touch_keys{138, 139, 140, 143, 151, 152, 153, 154};
    bool click_waiting = false, hide_allowed = false, rclick_allowed = false;
    bool project_message_hide = false, hide_uses_alpha = false, hide_touch_hold = false;
    std::map<std::int32_t, std::set<std::int32_t>> key_configuration;
    key_events::KeyEventRegistrySnapshot key_events;
    std::array<std::optional<ScriptTag>, 10> mode_events;
    std::optional<ScriptTag> window_default;
    std::map<std::int32_t, ScriptTag> window_events;
    std::array<std::string, 7> event_handlers;
    std::map<std::string, RuntimeSlotGlyphConfiguration, std::less<>> glyph_configurations;
    std::string active_glyph;
    std::vector<std::string> macro_files;
    std::map<std::string, std::string> magic_paths;
    bool read_tracking_enabled = true, last_already_read = false;
    ReadTracking::History read_marks;
    std::map<std::string, ScriptTag, std::less<>> saved_seplay;
    std::map<std::uint64_t, ScriptTag> sound_finishes; // Archive instance IDs.
    RuntimeSlotHistory history;
    PortableLayerTimelineState timeline;
    std::vector<RuntimeSlotLayerTweenRecovery> layer_tween_recoveries;
    RuntimeSlotLayerBankPolicy layer_bank_policy = RuntimeSlotLayerBankPolicy::buffered;
    // Complete values only: no running callback, iterator or Lua closure.
    EventQueueState events;
    DeferredLayerEventState deferred_events;
    // Values from the real already-executed CommandExec producer. The current
    // Script wait/deadline stays in Script; import does not request a new menu.
    std::optional<ExecMenuTransition> exec_menu_transition;
    std::optional<std::uint32_t> exec_menu_requested_at;
    // Explicit actual Group recipes, keyed by the shared Scene archive ID.
    // The bool records real membership-container sharing, never map equality.
    // Legacy values and an empty table retain the legacy Scene coordinator.
    std::map<PortableSceneNodeId, bool> actual_group_memberships;
    std::map<PortableSceneNodeId, RuntimeSlotEmoteLayer> emote_layers;
};

// Views2 uses canonical actual Text container identity before container-local owners.
// Container1 is RuntimeSlotState.text; extra containers are encoded exactly once.
struct RuntimeSlotTextReference {
    std::uint32_t container = 0;
    PortableTextOwnerId owner = 0;
    std::uint64_t page_generation = 0; // Actual CURRENT epoch; zero is valid.
};
struct RuntimeSlotTextContainer {
    std::uint32_t id = 0;
    PortableTextState text;
};
struct RuntimeSlotOverlayPosition {
    SceneProperties properties;
    LayerTransformState transform;
    LayerRenderStyle style;
    Sampling sampling = Sampling::nearest;
    std::uint32_t color_multiply = 0xffffff;
    bool intermediate_enabled = false;
    std::uint32_t intermediate_format = 2, surface_format = 2;
    std::optional<PixelRect> intermediate_extent;
    std::optional<FloatRect> intermediate_rectangle;
    LayerSurfaceAvailability surface = LayerSurfaceAvailability::unsupported;
    LayerSurfaceAvailability cache = LayerSurfaceAvailability::unsupported;
};

struct RuntimeSlotBacklogPage {
    BacklogPage source; // Exact View entry source, independent of later Store edits.
    float offset = 0, height = 0;
    double logical_height = 0;
    bool materialized = false;
    std::optional<RuntimeSlotTextReference> receiver;
    std::vector<BacklogVoiceSpan> voices; // CURRENT IDs only; no executable callback.
};
struct RuntimeSlotBacklogView {
    BacklogViewOptions options;
    RuntimeSlotTextReference shadow;
    RuntimeSlotTextReference source; // Actual primary entry receiver retained by C.
    std::optional<PortableSceneNodeId> source_root;
    std::array<std::vector<TextAlphaTween>,4> directional;
    std::uint8_t font_baseline = 0; // G explicit typed scope; never inferred from fonts.
    std::vector<RuntimeSlotBacklogPage> pages;
    std::uint32_t selected = 0;
    std::uint64_t session = 0;
    float top = 0, scroll_minimum = 0;
};
struct RuntimeSlotResidentView {
    PortableScriptResidentValue script;
    RuntimeSlotTextReference receiver;
    PortableSceneNodeId root = 0; // Rooted actual CURRENT property owner; zero for owned overlay.
    std::optional<RuntimeSlotOverlayPosition> overlay_position;
    // The supported current-only wrapper resolves both views to this exact cell.
    // Main capture proves same_owner; pure/import checks the existing alias graph.
    std::optional<RuntimeSlotBacklogView> backlog;
    std::uint32_t position = 0; // Views3 canonical property; replaces the standalone overlay value.
};
struct RuntimeSlotAttachedBacklog {
    PortableSceneNodeId root = 0;
    RuntimeSlotTextReference receiver;
    RuntimeSlotBacklogView view;
};
using RuntimeSlotPropertyId = std::uint32_t;
using RuntimeSlotEventCellId = std::uint32_t;
struct RuntimeSlotPropertyLocator { PortableSceneNodeId node = 0; bool next = false; };
struct RuntimeSlotEventCell {
    RuntimeSlotEventCellId id = 0;
    std::vector<RuntimeSlotPropertyLocator> live;
    RuntimeSlotLayerListeners value;
    bool previous_hit = false;
    Point drag_start{-1,-1}, layer_start{};
};
struct RuntimeSlotDetachedProperty {
    PortableSceneState scene; // Exactly one root node, archive node ID1.
    LayerTransformState transform;
    std::uint32_t color_multiply = 0xffffff;
    LayerSurfaceAvailability surface = LayerSurfaceAvailability::unsupported;
    LayerSurfaceAvailability cache = LayerSurfaceAvailability::unsupported;
    PortableImageId surface_image = 0, cache_image = 0;
};
struct RuntimeSlotPropertyCell {
    RuntimeSlotPropertyId id = 0;
    RuntimeSlotEventCellId event = 0;
    std::vector<RuntimeSlotPropertyLocator> live;
    std::optional<RuntimeSlotDetachedProperty> detached;
};
struct RuntimeSlotTemporaryDragBinding { RuntimeSlotPropertyId property = 0; bool next = false; };
struct RuntimeSlotTemporaryDragCell {
    RuntimeSlotEventCellId event = 0;
    bool original_draggable = false;
    std::vector<RuntimeSlotTemporaryDragBinding> bindings;
};
struct RuntimeSlotBacklogOutgoing {
    RuntimeSlotTextReference receiver; // Same actual CURRENT owner plus its retained OUT.
    std::optional<PortableSceneNodeId> root;
    RuntimeSlotPropertyId position = 0; // Actual shared position cell, including orphan cells.
};
// Views4 records only the already supported ordinary Group/leaf owner graph.
using RuntimeSlotSourceId = std::uint32_t;
struct RuntimeSlotSourceOwner {
    RuntimeSlotSourceId id=0;
    PortableImageId image=0;
    unsigned format=2;
    std::uint64_t captured_revision=0; // Fact only; imported mutable owners start a fresh revision.
};
struct RuntimeSlotSurfaceAlias {
    LayerSurfaceAvailability availability=LayerSurfaceAvailability::unsupported;
    PortableImageId image=0;
    RuntimeSlotSourceId source=0;
};
struct RuntimeSlotIntermediateReceiver {
    std::uint32_t id=0;
    RuntimeSlotPropertyId property=0;
};
struct RuntimeSlotPropertySources {
    RuntimeSlotSourceId node=0;
    RuntimeSlotSurfaceAlias surface,cache;
};
struct RuntimeSlotOrdinaryOwner {
    std::uint32_t id=0;
    bool group=false,current_only=false,shared_children=false;
    unsigned intermediate_format=2;
    bool intermediate_enabled=false;
    std::array<RuntimeSlotSurfaceAlias,2> intermediate;
    std::array<std::uint32_t,2> intermediate_receivers{}; // Actual GPU receiver aliases; zero means absent.
    RuntimeSlotPropertyId current=0,next=0;
    std::array<std::map<std::string,std::uint32_t>,2> children;
    std::uint32_t threshold=0;
    std::array<float,4> drag_area{};
    unsigned surface_width=0,surface_height=0;
    std::optional<std::uint8_t> filled_alpha;
};
struct RuntimeSlotBoundAnimationFrame {
    std::uint32_t time_ms=0;
    std::uint32_t owner=0; // Zero for terminal end entry; otherwise ordinary owner catalog ID.
};
struct RuntimeSlotBoundAnimation {
    std::uint32_t id=0;
    std::vector<RuntimeSlotBoundAnimationFrame> frames;
    std::uint32_t start_ms=0,frame_time_ms=0,dirty=4;
    std::int32_t remaining_repeat=-1;
    std::uint64_t cycle=0;
    bool completed=false;
    std::optional<std::uint32_t> last_now;
};
struct RuntimeSlotOrdinaryGraph {
    std::vector<RuntimeSlotOrdinaryOwner> owners;
    std::map<PortableSceneNodeId,std::uint32_t> placements,tween_targets;
    std::map<RuntimeSlotPropertyId,std::uint32_t> backlinks;
    std::vector<RuntimeSlotSourceOwner> sources;
    std::vector<RuntimeSlotIntermediateReceiver> intermediate_receivers;
    std::map<RuntimeSlotPropertyId,RuntimeSlotPropertySources> property_sources;
    std::array<std::map<PortableSceneNodeId,RuntimeSlotSourceId>,2> scene_sources;
    std::vector<RuntimeSlotBoundAnimation> animations;
    std::map<RuntimeSlotPropertyId,std::uint32_t> property_animations;
    std::vector<RuntimeSlotPropertyId> displayed_animations;
};
struct RuntimeSlotViews {
    static constexpr std::uint32_t current_version = 4;
    std::uint32_t version = 1; // Retain the old empty eight-byte domain by default.
    std::vector<RuntimeSlotTextContainer> containers;
    std::array<std::vector<TextAlphaTween>,4> directional; // Actual Runtime BackLog configuration, also while inactive.

    std::optional<RuntimeSlotResidentView> resident; // One real Hide OR Backlog.
    // Actual successful RP/start-page qualifications. No guessed font baseline.
    std::vector<RuntimeSlotTextReference> history_font_origins;
    std::vector<RuntimeSlotAttachedBacklog> attached_backlogs;
    std::vector<RuntimeSlotBacklogOutgoing> outgoing_backlog;
    std::vector<RuntimeSlotEventCell> event_cells;
    std::vector<RuntimeSlotPropertyCell> properties;
    std::vector<RuntimeSlotTemporaryDragCell> temporary_drag;
    RuntimeSlotOrdinaryGraph ordinary;
};

struct RuntimeSlotState {
    static constexpr std::uint32_t current_version = 1;
    std::uint32_t version = current_version;
    SlotHeader header;
    SlotDisplayMetadata display;
    PortableScriptState script; // Includes exact typed main/locals and lua.*.
    std::vector<RuntimeSlotProgram> programs;
    PortableTextState text;
    std::array<PortableSceneState, 2> scenes;
    std::array<PortableLayerTreeState, 2> layer_trees;
    PortableAudioState audio;
    PortableImages images;
    PortableRandomState random;
    RuntimeSlotExtras extras;
    RuntimeSlotViews views;
};
struct RuntimeSlotLimits {
    static constexpr std::size_t maximum_extras_bytes = 24 * 1024 * 1024;
    static constexpr std::size_t maximum_program_bytes = 18 * 1024 * 1024;
    std::size_t extras_bytes = maximum_extras_bytes;
    std::size_t program_bytes = maximum_program_bytes;
    SlotLimits slot;
    PortableScriptWireLimits script;
    PortableTextWireLimits text;
    PortableSceneLimits scene;
    PortableLayerTreeLimits layer_tree;
    PortableAudioWireLimits audio;
    PortableImageLimits images;
    PortableRandomWireLimits random;
    BacklogLimits history;
    ReadTrackingLimits read_tracking;
    PortableLayerTimelineLimits timeline;
};
// Pure admission: no IO, Lua execution, service creation, media or publication.
// Compatibility is an explicit embedding identity, never a package scan.
// Every domain, object/reference table and common logical clock is validated.
void validate_runtime_slot_state(const RuntimeSlotState&, const SlotCompatibility&,
                                 RuntimeSlotLimits = {});
// The reusable schema performs the same complete joint admission as decoding;
// it has no mutable per-call state and is safe to reuse for separate records.
SlotSchema runtime_slot_schema(const SlotCompatibility&, RuntimeSlotLimits = {});
SlotRecord runtime_slot_record(const RuntimeSlotState&, const SlotCompatibility&,
                              RuntimeSlotLimits = {});
std::string encode_runtime_slot_state(const RuntimeSlotState&, const SlotCompatibility&,
                                     RuntimeSlotLimits = {});
RuntimeSlotState decode_runtime_slot_state(std::string_view, const SlotCompatibility&,
                                          RuntimeSlotLimits = {});
// Pure owning graph admission returns the Script3 value capability only after
// complete Text/Scene/alias/view receiver references have been checked.
PortableScriptResidentValues runtime_slot_resident_values(const RuntimeSlotState&, RuntimeSlotLimits = {});
} // namespace selenis
