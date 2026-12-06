// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "contracts.hpp"
#include "resources.hpp"
#include "random.hpp"
#include "commands.hpp"
#include "logging.hpp"
#include "events.hpp"
#include "variables.hpp"
#include "scripts.hpp"
#include "stage_viewport.hpp"
#include "asb.hpp"
#include "iet.hpp"
#include "images.hpp"
#include "surfaces.hpp"
#include "input.hpp"
#include "font_cache.hpp"
#include "audio.hpp"
#include "media_audio.hpp"
#include "audio_fades.hpp"
#include "host_services.hpp"
#include "skip_commands.hpp"
#include "wt_commands.hpp"
#include "variable_commands.hpp"
#include "key_events.hpp"
#include "window_events.hpp"
#include "key_config.hpp"
#include "macro_commands.hpp"
#include "autosave_commands.hpp"
#include "text_layers.hpp"
#include "backlog.hpp"
#include "backlog_view.hpp"
#include "dialog_commands.hpp"
#include "image_loader.hpp"
#include "layer_tree.hpp"
#include "layer_commands.hpp"
#include "layer_event_registry.hpp"
#include "layer_property_owner.hpp"
#include "layer_timeline.hpp"
#include "anime_commands.hpp"
#include "layer_shaders.hpp"
#include "isolated_file_store.hpp"
#include "lua_system_services.hpp"
#include "lua_pluto.hpp"
#include "freetype_font.hpp"
#include "avoid_configuration.hpp"
#include "video_commands.hpp"
#include "video_service.hpp"
#include "variable_persistence.hpp"
#include "system_configuration.hpp"
#include "startup_state.hpp"
#include "runtime_slots.hpp"
#include <functional>
#include <memory>
#include <string_view>

namespace serica { class PsbFrameRenderer; }
namespace selenis {
class LayerGpuResetServices;
class Host {
public:
    virtual ~Host() = default;
    virtual std::uint64_t milliseconds() const = 0;
    virtual const InputSnapshot& input() const noexcept = 0;
};
class HeadlessHost final : public Host {
public:
    std::uint64_t milliseconds() const override { return milliseconds_; }
    const InputSnapshot& input() const noexcept override { return input_; }
    void set_milliseconds(std::uint64_t value) noexcept { milliseconds_ = value; }
    void set_input(InputSnapshot value);
private:
    std::uint64_t milliseconds_ = 0;
    InputSnapshot input_;
};
class SystemHost final : public Host {
public:
    std::uint64_t milliseconds() const override;
    const InputSnapshot& input() const noexcept override { return input_; }
private:
    InputSnapshot input_;
};
// Provenance for an embedding policy; a diagnostic's code still identifies the
// failure. An unresolved alias never admits a missing mounted include resource.
enum class ScriptDiagnosticOrigin { unknown, include_resource };
struct ScriptDiagnostic {
    std::string code;
    std::string resource;
    std::string message;
    std::optional<CommandObservation> command;
    ScriptDiagnosticOrigin origin = ScriptDiagnosticOrigin::unknown;
};
enum class ReferenceCommandProfile { none, android_arm64_rev3294 };
// Strict remains the component/audit contract. Gameplay may opt in to the
// evidenced native Log-and-Return branches; invariants and budgets stay errors.
enum class CommandErrorPolicy { strict, log_and_return };
struct ReferenceCommandStats {
    ReferenceCommandProfile profile = ReferenceCommandProfile::none;
    std::uint64_t caption_no_effect_dispatches = 0;
};
struct ScreenshotOutput {
    std::shared_ptr<IsolatedFileStore> store;
    std::string name_space;
};
// The runtime owns the modal caret. The host owns presentation and may report
// failure asynchronously; closing the session cancels outstanding callbacks.
class PlatformFullscreenVideo {
public:
    virtual ~PlatformFullscreenVideo() = default;
    virtual VideoInfo info() const = 0;
};
using OpenPlatformFullscreenVideo = std::function<std::unique_ptr<PlatformFullscreenVideo>(
    const std::string& resource, std::shared_ptr<const ResourceStream> source,
    const VideoCommandRequest& request, std::int32_t gain, const VideoDecodeLimits& limits)>;
struct RuntimeOptions {
    // Explicit project embedding policy, not the official startup seed.
    std::uint32_t random_seed = RandomGenerator::default_seed;
    LogOptions logging;
    std::function<void(const LogEntry&)> log_sink;
    std::function<void(const EventRecord&)> event_sink;
    // Empty selects actual compile-platform metadata, never the reference OS.
    std::function<std::string()> platform_string;
    // Explicit reference disposition, not the actual platform or a title backend.
    ReferenceCommandProfile reference_command_profile = ReferenceCommandProfile::none;
    // Explicit notification contract, independent of compile OS/reference profile.
    // Registration/profile are instance configuration, outside checkpoints.
    WindowNotificationProfile window_notification_profile = WindowNotificationProfile::none;
    SurfaceLimits surface_limits;
    ImageLoadLimits layer_image_limits;
    SceneLimits layer_scene_limits;
    LayerTreeLimits layer_tree_limits;
    LayerTimelineLimits layer_timeline_limits;
    std::size_t input_max_touches = 64;
    std::size_t input_max_history_points = 256;
    FontCacheLimits font_cache_limits;
    AudioLimits audio_limits;
    HttpResponseLimits http_response_limits;
    // Explicit read-only resource library; no OS IO, save files or write modes.
    bool enable_readonly_lua_io = false;
    ResourceLimits lua_io_limits;
    // Logical Stage dimensions, explicitly supplied by the embedding.
    std::optional<ScreenDimensions> screen_dimensions;
    // Queried only by var system=fullscreen; no implicit HEADLESS/window default.
    FullscreenQuery fullscreen;
    // Original named-input contract; absent provider remains unsupported.
    ExecutableParametersQuery executable_parameters;
    // Actual prepared-atlas layout supplied by the embedding; no fake glyphs.
    TextLayoutProvider text_layout;
    // Per-message owned plain layout; mutually exclusive with text_layout.
    TextFontResolver text_font;
    TextPageGeometry text_geometry;
    BacklogLimits backlog_limits;
    // Optional platform FreeType backend consuming only mounted resources.
    bool enable_resource_fonts = false;
    // Synchronous native story-status intents (Stop/@/ordinary new1),
    // required at an unsuppressed save point; never implicit disk IO.
    SaveIntentCallback story_save;
    // Actual selected/skip effect configuration, empty when no effect is set.
    std::function<std::vector<TextAlphaTween>(bool)> text_tweens;
    // Explicit notification delivery only, never native modal result/input parity.
    DialogNotificationProvider dialog_notification;
    // Explicit preview provider: omit the selected message's real draw commands
    // while hidden. Not native window fades, text tweens, links or dragging.
    bool enable_project_message_hide = false;
    // Appended to preserve positional initialization of existing options.
    // Fixed for ASB/cache/label/macro consumers; values and ASB sources stay strict.
    IdentifierPolicy asb_identifier_policy = IdentifierPolicy::strict_utf8;
    // Accepted presentation pauses the script until this Runtime receives its
    // matching token. Title/message only; native results and text input excluded.
    DialogModalProvider dialog_modal;
    LayerShaderCompiler layer_shader_compiler;
    // The Windows gameplay renderer draws the ordinary layer if its named
    // custom program has not been registered. Strict embeddings reject.
    bool use_default_for_missing_layer_shader = false;
    // Explicit embedding-owned IO overlay. Never a resource or personal-save root.
    // The mounted resource reader stays read-only; store contents are outside
    // script/playback checkpoints and survive same-Runtime continuation changes.
    std::shared_ptr<IsolatedFileStore> lua_io_store;
    bool enable_lua_system_services = false;
    // wall_time also supplies var system=unixtime, independently of Lua service installation.
    LuaSystemServicesOptions lua_system_services;
    // Explicit initial system-variable producer; only actual Windows metadata
    // from the supplied service can populate s.windowsversion. No script-OS fallback.
    bool initialize_lua_platform_variables = false;
    FreeTypeMissingGlyphPolicy resource_missing_glyph_policy = FreeTypeMissingGlyphPolicy::Reject;
    // Explicit bounded data-graph persistence. Uses the versioned Bridge wire;
    // Full native saves, Lua closures and coroutine state are not supported.
    bool enable_lua_pluto = false;
    LuaPlutoLimits lua_pluto_limits;
    LuaPlutoWriteFormat lua_pluto_write_format = LuaPlutoWriteFormat::native_data_le64;
    // Explicit embedding budgets; the default remains bounded at 64 MiB.
    FreeTypeFontLimits resource_font_limits;
    // Debug request capture is opt-in and outside persisted engine state.
    bool observe_commands = false;
    // An embedding-owned save namespace; no fallback to mounted game resources.
    // The provider validates its paths and returns metadata without reading bytes.
    ResourceExists save_resource_exists;
    bool enable_resource_video = false;
    OpenPlatformFullscreenVideo open_platform_fullscreen_video;
    ResourceStreamLimits video_stream_limits;
    VideoDecodeLimits video_decode_limits;
    VideoServiceLimits video_service_limits;
    // Two owner caches isolate current/next passes. Their independent retained
    // capacity is at most twice these limits, in addition to active Scene work.
    bool enable_scene_raster_cache = false;
    SceneRasterCacheLimits scene_raster_cache_limits;
    // Explicit global/system/read-mark namespace. A configured owner loads its
    // versioned Bridge data before platform metadata initialization. Mounted
    // game resources and personal/native saves are never a fallback.
    std::optional<VariablePersistenceOptions> variable_persistence;
    // Explicit first construction only: readonly system.ini, typed defaults,
    // bounded embedding cache policy, macro.iet search seed and real Boot start.
    // No profile infers script OS, native version or an actual platform window.
    // Explicit configuration CHARSET selects the raw native-profile frontend;
    // physical INI source decoding is a separate boundary.
    // Active side/power/NO_SAVE consumers and complete native Init are excluded.
    std::optional<SystemConfigurationOptions> system_configuration;
    // Original stable-body joint save/load; explicit admission and preparation
    // budgets apply before IO/publication. Arbitrary active VM state is absent.
    std::optional<RuntimeSlotOptions> story_slots;
    std::optional<ScreenshotOutput> screenshot_output;
    // Honest embedding metadata and fixed startup defaults. Selected explicitly
    // or by system_configuration; restores retain their saved/current banks.
    std::optional<StartupMetadata> startup_metadata;
    std::optional<SaveDataPath> host_save_path;
    void set_save_data_path(SaveDataPath selected, bool explicitly_configured);
    // Explicit raw script profile; the old strict UTF8 frontend stays default.
    // Physical system.ini decoding is separate. This owned tag.ini document
    // retains its selected script-byte representation across owner rebuilds.
    EngineCharset script_charset = EngineCharset::utf8;
    bool enable_native_iet_frontend = false;
    std::optional<IniDocument> iet_tag_configuration;
    // Original host configuration: independent down-in/down-out/up-in/up-out
    // owning banks. Native token-specific direction defaults are not inferred.
    BacklogTweenBanks backlog_tweens;
    // An actual rendering service supplied by the embedding. The optional GLES
    // renderer implements this; absence preserves the explicit CPU factory.
    std::shared_ptr<LayerGpuResetServices> layer_gpu_renderer;
    // Synchronous associated RGBA8 render for ordinary transition snapshots.
    // The embedding owns the rendering context and must not reenter Runtime.
    // An empty callback preserves CPU capture; raw Surface output is not accepted.
    // Also serves the legacy takess path if there is no display capture service.
    std::function<PixelFrame(const DrawList&,RenderLimits)> transition_frame_renderer;
    // Sample the completed display frame and its physical anchors. An empty
    // result means this presenter has no completed frame. Unbound embeddings
    // retain the legacy synchronous scene screenshot. Failures preserve the
    // previous capture. The associated bytes are retained until savess.
    std::function<std::optional<StageFrameCapture>(RenderLimits)> capture_displayed_frame;
    bool stage_side_cut_supported = false;
    // Input policy is chosen by the embedding at construction and survives a slot load.
    bool pc_touch_compat = false;
    bool allow_script_pointer_warp = true;
    // The host pumps touch time independently of the clamped script clock.
    bool host_drives_touch_clock = false;
    // Embedding-chosen encoded font; the core never searches the OS. When
    // absent, faces stay empty and each print block fails Init.
    std::shared_ptr<const std::string> platform_default_font;
    CommandErrorPolicy command_error_policy = CommandErrorPolicy::strict;
    // One host can opt out before discovery, even if the module is installed.
    bool allow_serica_provider = true;
    // Defer loading the optional Serica provider when allowed by the host but
    // the mounted game has no E-mote resources, preserving Lua method
    // visibility without triggering dlopen("libserica.so").
    bool defer_serica_provider = false;
    bool enable_psb_emote = false;
    // Optional E-mote GPU raster service, separate from ordinary layer rendering.
    std::shared_ptr<serica::PsbFrameRenderer> psb_frame_renderer;
    // Optional owned straight-RGBA8 capture of the associated, quantized
    // transition frame. The service can decline a frame (precision/limits).
    std::function<std::optional<RgbaImage>(const DrawList&,RenderLimits)> transition_surface_renderer;
};
struct ScriptStepResult {
    std::size_t consumed = 0;
    bool waiting = false;
    bool finished = false;
    bool budget_exhausted = false;
};
struct ScriptFrameResult {
    ScriptStepResult script;
    bool stopped_by_key_event = false;
    bool stopped_by_avoid = false;
};
// Read-only owner phase diagnostics, separate from native layer information.
struct LayerPublicationStatus {
    bool buffered = false;
    bool pending = false;
    bool editing = false;
    bool transition_active = false;
    std::size_t deferred_events = 0;
    bool deferred_replay = false;
};
// Project observation of the actual private history/view owner, not a native Lua return.
struct BacklogViewStatus {
    bool active=false, menu=false;
    BacklogViewMode mode=BacklogViewMode::pages;
    std::size_t pages=0;
    std::pair<std::int32_t,std::int32_t> displayed{-1,-1};
    float top=0, scroll_minimum=0;
};
struct LuaCallStats {
    std::size_t calls = 0;
    std::size_t failures = 0;
    std::size_t active_frames = 0;
};
struct ScriptResourceInfo {
    std::string source;
    std::size_t serialized_record_count = 0;
    std::size_t block_count = 0;
    std::vector<std::size_t> record_offsets;
    std::map<std::string, std::size_t> labels;
    std::size_t lua_blocks = 0;
    std::size_t lua_failures = 0;
};
struct IetResourceInfo {
    std::string source;
    std::size_t block_count = 0;
    std::vector<std::size_t> record_offsets;
    std::map<std::string, std::size_t> labels;
    std::size_t lua_blocks = 0;
    std::size_t lua_failures = 0;
};
// Owning same-Runtime continuation checkpoint, not a native serialized snapshot.
class RuntimeScriptCheckpoint {
public:
    RuntimeScriptCheckpoint() = default;
    bool valid() const noexcept { return static_cast<bool>(data_); }
private:
    friend class Runtime;
    struct Data;
    std::shared_ptr<const Data> data_;
};
// Same-Runtime script/variables plus actual PCM playback, not a Lua/engine save.
class RuntimePlaybackCheckpoint {
public:
    RuntimePlaybackCheckpoint() = default;
    bool valid() const noexcept { return static_cast<bool>(data_); }
private:
    friend class Runtime;
    struct Data;
    std::shared_ptr<const Data> data_;
};
// A qualified existing Link group in one actual text container. The token does
// not keep a retired Runtime alive; restoring/replacing its owner invalidates it.
class RuntimeTextLink {
public:
    RuntimeTextLink() = default;
    TextLinkId id() const noexcept { return link_; }
private:
    friend class Runtime;
    std::weak_ptr<const TextLayers> container_;
    TextOwnerId text_ = 0;
    TextLinkId link_ = 0;
};
class Runtime {
public:
    using CommandHandler = std::function<void(const ScriptTag&)>;
    explicit Runtime(std::shared_ptr<Host> host, std::shared_ptr<const Resources> resources = nullptr,
                     RuntimeOptions options = {});
    ~Runtime();
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;
    Runtime(Runtime&&) = delete;
    Runtime& operator=(Runtime&&) = delete;
    void run(std::string_view source, const char* chunk_name = "selenis", EngineCharset source_charset=EngineCharset::utf8);
    void run_resource(std::string_view path);
    // Explicit serial request ingress, without network listening or HTTP parsing.
    HttpDispatchResult dispatch_http_lua_post(std::string_view source, std::string_view function,
                                             const HttpResponseService::Consumer& consume);
    std::string http_response() const;
    InputSettings input_settings() const;
    void set_input_ratio(float ratio);
    void set_input_anchor(Point anchor);
    void report_mouse_position(RawLayerPoint raw);
    void set_touch_keys(const std::set<std::int32_t>& keys);
    // Explicit serial ingress; does not advance Host time or frame identity.
    bool touches_began(std::int32_t id, Point point, std::uint64_t milliseconds);
    void touches_moved(std::int32_t id, Point point, std::uint64_t milliseconds);
    void touches_ended(std::int32_t id, Point point, std::uint64_t milliseconds);
    void cancel_touches(std::uint64_t milliseconds);
    void advance_input_frame(std::uint64_t milliseconds);
    // Serial core keys 0..255; others return false. Queries do not consume edges.
    // An accepted script step advances each owned key once; an explicit input
    // frame prepares that phase so the following script step cannot advance twice.
    // This bank is not part of script/playback checkpoints or a platform backend.
    bool report_key_press(std::int32_t key, bool pressed);
    bool report_key_push(std::int32_t key);
    bool cancel_key_press(std::int32_t key);
    // Explicit serial project phase: running/click-wait and Stop with no debug
    // target. Other statuses return nullopt; live input feeds actual events.
    std::optional<key_events::PumpResult> pump_key_events();
    key_events::KeyEventRegistrySnapshot key_event_registry() const;
    // A separate owned registry snapshot, excluded from script/playback tokens.
    void restore_key_event_registry(const key_events::KeyEventRegistrySnapshot& snapshot);
    // Constructor-thread ingress, ordinary owned status 0/1/3/4 only. No OS
    // messages or Android Back/pause mapping. Unsupported admission has no effects;
    // downstream errors throw and retain already-published callback/variable effects.
    WindowNotificationResult notify_window_action(WindowAction action);
    // Explicit embedding contract, not the native command catalog or frame loop.
    void register_command(std::string name, CommandHandler handler);
    void dispatch_tag(const ScriptTag& tag);
    LuaCallStats lua_call_stats() const;
    ReferenceCommandStats reference_command_stats() const noexcept;
    SkipCommandState skip_command_state() const;
    AutomodeCommandState automode_command_state() const;
    // Session read history consumes registered program blocks, excluding FIFO
    // and direct tags. Independent of script/playback checkpoint restoration.
    bool read_tracking_enabled() const;
    bool has_read_script_block(std::string_view file, std::int32_t index) const;
    // Owned macro search list; separate from script/playback checkpoints.
    std::vector<std::string> macro_files() const;
    std::int32_t autosave_mode() const;
    std::optional<BacklogPage> backlog_page(std::size_t index) const;
    std::size_t backlog_size() const;
    bool backlog_write_enabled() const;
    BacklogViewStatus backlog_view_status() const;
    // Bridge-owned process-local capture: holds real row/container leases for
    // host drawing/voice lifetime. No Replay/Ready/tick; not an official API.
    std::optional<BacklogViewSnapshot> backlog_view_snapshot() const;
    // Serial actual scroll ingress. Requires a bound scroll owner, advances no clock or Frame.
    void scroll_backlog(float delta);
    // Explicit completed selected-message publication; not the native Rp lifecycle.
    BacklogAppendResult commit_text_backlog(std::optional<std::string_view> mode = std::nullopt);
    TextLayersSnapshot text_layers_snapshot() const;
    // Enumerates actual groups without Ready/draw or target copying. Typed
    // embedding callbacks enter the existing frame's click/over/out dispatch.
    std::vector<RuntimeTextLink> text_links(std::string_view message = "") const;
    void set_text_link_callbacks(const RuntimeTextLink& link,const TextLinkCallbacks& callbacks);
    // Explicit debug views, not native get_layer_info returns.
    std::vector<LayerTreeEntry> layer_tree_snapshot(bool pending = false) const;
    std::optional<LayerEventNodeState> layer_event_state(std::string_view layer, bool pending = false) const;
    // Explicit owner entry; same draggable gate and live dragin consumer as Stage.
    void begin_layer_drag(std::string_view layer);
    // Explicit typed CLayerSet-style setter: current then distinct next. Ordinary
    // lyprop remains a next-clone operation. No Lua/tag field is invented here.
    void set_layer_properties(std::string_view layer,const LayerDirectPropertyUpdate& update);
    // Existing actual ordinary Group only; stable bank topology and no active
    // tween aliases. Clone installs NEXT; assignment preserves destination owner.
    void clone_layer(std::string_view source,std::string_view destination,bool copy_state);
    void assign_layer(std::string_view destination,std::string_view source);
    std::optional<LayerLogicalGeometry> layer_logical_geometry(std::string_view layer,bool pending=false) const;
    // Pure selected-bank values, including hidden and nonpositive-scale layers.
    // Returns the full held key and raw vague/step pair without Display, resource
    // loading or cache creation. This owning value is not a retained property alias.
    std::optional<LayerRenderStyle> layer_render_style(std::string_view layer,bool pending=false) const;
    // An owning alias to an existing property. This query creates no owner.
    std::optional<LayerPropertyView> layer_property_view(std::string_view layer,bool pending=false) const;
    // Already completed current/next supplier; no implicit draw, source sample,
    // provider call or writable-bank fork. Ordinary Group warm output is separate
    // from a property foreground cache. Unsupported subtypes stay explicit.
    std::optional<LayerSurfaceAlias> layer_surface(std::string_view layer,bool pending=false) const;
    // Generic listener writes preserve modes: current then distinct next, with
    // independently copied targets and completed-prefix effects on failure.
    // Explicit pending=true selects that leaf only. Copying guards replacement
    // and recursive Scene mutation; emission may delete its containing layer.
    // Stored copies include disabled listeners.
    bool set_native_layer_listener(std::string_view layer,LayerEventType type,
        const OwnedEventCallback& callback,bool penetration=false,bool pending=false);
    std::optional<OwnedLayerListener> copy_native_layer_listener(std::string_view layer,
        LayerEventType type,bool pending=false);
    bool set_native_layer_listener_enabled(std::string_view layer,LayerEventType type,
        bool enabled,bool pending=false);
    // Real Scene input producer; numeric ordinary layers and types 0..2 only.
    // Hit geometry/input mapping are a documented project subset. Listener
    // one-shot/status/deferred rules follow the pinned static contract.
    void bind_layer_event(std::string_view layer, unsigned type, const EventRecord& event,
                          bool repeated = false);
    void unbind_layer_event(std::string_view layer, unsigned type);
    void set_layer_events_suppressed(bool suppressed);
    std::size_t pending_deferred_layer_events() const noexcept;
    bool project_message_hidden() const noexcept;
    // Explicit prepared-position publication, separate from native font layout.
    void prepare_text();
    // Serial display preparation: Ready caches and admitted layer-video owners
    // consume the current logical frame clock. Completion dispatch stays in the
    // next ordinary owner pump; const does not make this a pure state query.
    DrawList draw_list(unsigned width, unsigned height, Color clear = {0,0,0,0}) const;
    // Ordinary pending-layer display preparation; consumes DisplayNext media
    // and Ready in the chosen view. Its pixels are not native system-query data.
    // Successful Scene preparation can also retain this bank's allocation size.
    DrawList pending_layer_draw_list(unsigned width, unsigned height, Color clear = {0,0,0,0}) const;
    LayerPublicationStatus layer_publication_status() const;
    std::size_t pending_layer_tweens() const;
    // Explicit embedding save point, not native lifecycle wiring or disk success.
    void dispatch_save_request(SaveTrigger trigger, const ScriptTag& tag,
                               const SaveIntentCallback& consume);
    // Explicit project ingress, not native key-config actions or a Lua SDK API.
    void set_skip_activity(bool command_skip, bool control_skip);
    // Explicit owner ingress. Native key actions, icon/sync and auto timers are excluded.
    bool set_automode_activity(bool enabled, bool force = false);
    void enqueue_tag(const ScriptTag& tag);
    std::size_t pump_commands(std::size_t budget = 256);
    std::size_t pending_commands() const noexcept;
    void clear_commands();
    // Explicit owned blocks, separate from the full native LoadScript lifecycle.
    void register_program(std::string id, std::vector<ScriptTag> blocks,
                          std::map<std::string, std::size_t> labels = {});
    // Resolve/load without selecting; cache hits do not repeat loading Lua.
    std::optional<std::string> load_script_program(std::string_view logical_id);
    // Reset supported view/playback/input owners, then load/select configured
    // Boot. Restore skips defaults/g/s-load/fixed bank; Lua VM and script cache
    // stay live. Boot comes from system_configuration or start_boot_script.
    bool initialize(bool restore = false);
    AsbDocument read_asb_resource(std::string_view path);
    // Decode and register without starting; loader-time lua blocks are rejected.
    ScriptResourceInfo register_asb_program(std::string id, std::string_view path);
    // Explicit loader phase: diagnose Lua errors, clear bodies, then register.
    // No implicit start, native cache/fallback or rollback of executed Lua effects.
    ScriptResourceInfo load_asb_program(std::string id, std::string_view path);
    IetDocument read_iet_resource(std::string_view path);
    // Explicit text subset; ordinary registration rejects loader-time Lua.
    IetResourceInfo register_iet_program(std::string id, std::string_view path);
    // Explicit loader phase: execute and clear owned Lua bodies, then register.
    // Other tags are not executed; no implicit start or game initialization.
    IetResourceInfo load_iet_program(std::string id, std::string_view path);
    // Owned CPU pixels from explicit mounts; no Lua Surface or GPU object.
    RgbaImage read_png_resource(std::string_view path, ImageLimits limits = {});
    RgbaImage read_image_resource(std::string_view path, ImageLoadLimits limits = {});
    // CPU Surface bindings; reads retain pixels without acquiring a bind lease.
    SurfaceCache::Image surface_image(std::string_view path);
    SurfaceStats surface_stats() const;
    // Owner-only diagnostics; never pumps workers, reads providers or consumes failures.
    SurfaceDiagnostics surface_diagnostics() const;
    // Exact prepacked-key lookup, separate from native font selection/layout.
    std::optional<FontGlyph> font_glyph(const FontKey& key) const;
    FontCacheStats font_cache_stats() const;
    FontRestoreResult restore_font_cache(std::string_view prefix);
    // Explicit serial PCM consumption and frame delivery; no device output.
    AudioMixResult audio_mix(std::size_t frames);
    // Exclusive ordinary PCM consumer; its mix may run on one other thread.
    // Runtime, variables and EOF delivery remain owner-only; internal audio
    // curves follow actual sample consumption. An enabled video backend rejects
    // this ordinary-only opt-in instead of omitting movie audio. Runtime or audio
    // state replacement retires the token; the host must discard old blocks.
    AudioOutput open_audio_output();
    MediaAudioOutput open_media_audio_output();
    // Owner-only system-volume publication; the media output owns ongoing
    // decoder work and sample time. Never consumes PCM or calls Lua here.
    void prepare_media_audio();
    void close_audio_output();
    // Explicit owner clock tick; applies captured-handle gain/pan curves.
    void advance_audio_fades(std::uint32_t now);
    std::size_t pending_audio_fades() const;
    std::vector<AudioHandle> pump_audio_completions();
    std::optional<AudioHandle> audio_handle(std::string_view id) const;
    std::optional<AudioHandle> default_audio_handle() const;
    SoundInfo audio_info(AudioHandle handle) const;
    // Actual captured playback origin; unknown legacy instances and retired
    // handles return nullopt. Engaged zero is the native stopped/start sentinel.
    std::optional<std::uint32_t> audio_start_time(AudioHandle handle) const;
    AudioStats audio_stats() const;
    // Owned ordinary-dispatch SE tag map, independent of audio checkpoints.
    // An engaged blank tag is a retained non-loop entry. No native wire/replay
    // or internal flag=true save/restore caller is supplied by this query.
    std::optional<ScriptTag> saved_seplay_tag(std::string_view id) const;
    void stop_audio(AudioHandle handle);
    void set_audio_gain(AudioHandle handle, std::int32_t gain);
    void set_audio_pan(AudioHandle handle, std::int32_t pan);
    AudioCheckpoint checkpoint_audio_state() const;
    void restore_audio_state(const AudioCheckpoint& checkpoint);
    // Explicit host publication, not the native worker's automatic publication.
    std::size_t pump_surface_results();
    bool wait_for_surface_results(std::chrono::milliseconds timeout);
    std::vector<SurfaceFailure> take_surface_failures();
    void start_script(std::string_view id);
    // Start a registered program and retain its id for the next initialization.
    void start_boot_script(std::string_view id);
    VariableCommit save_persistent_variables(bool force = false);
    bool load_persistent_variables();
    const std::vector<std::string>& protected_native_persistence_files() const noexcept;
    bool global_variables_dirty() const noexcept;
    ScriptStepResult step_script(std::uint32_t now, bool decision = false, std::size_t budget = 256);
    // Explicit project input phase: roles 0/14 feed existing wait/skip consumers;
    // ordinary confirmation does not release an owned Stop.
    // Numeric Lua queries and the raw key-event bank are independent.
    ScriptStepResult step_script_from_input(std::uint32_t now, std::size_t budget = 256);
    // Shared owner frame: text/layer/anime/audio fades, transition completion,
    // configured key publication, Stage, PCM completion, onEnterFrame, then
    // bounded control/FIFO/script/raw-key/wait phases. Callbacks see advanced
    // media; modal state freezes input/script while the prelude continues.
    // Device/touch samples and Surface publication remain supplied by the
    // embedding. Optional simulated_pcm_frames consumes/discards up to one
    // output second of PCM after Stage, before EOF delivery; default zero does
    // not mix. Actual output uses the independent audio_mix/device producer.
    // Native deferred functions/volume sync are not provided.
    // Command-created/restored waits pause the frame; raw stop retains transfers.
    ScriptFrameResult step_script_frame(std::uint32_t now, std::size_t budget = 256,
                                       std::size_t simulated_pcm_frames = 0);
    std::set<std::int32_t> configured_keys(std::int32_t role) const;
    // Owned configuration; operational role15/16 consumption requires full
    // script frames, an explicit viewport, ordinary views and windowbutton0.
    AvoidConfigurationState avoid_configuration() const;
    bool avoid_active() const;
    ScriptPosition script_position() const;
    ScriptStackSnapshot inspect_script_stack() const;
    // Flat current-position update only; no state/stack restoration or loading.
    void set_script_position(std::optional<std::string_view> file, std::optional<std::size_t> index);
    std::int32_t script_status() const noexcept;
    // Project observation only; rendering must not prepare text inside an owned transition.
    bool scene_transition_active() const noexcept;
    bool window_frame_may_repeat() const noexcept;
    // Rendering can fail after draw_list() has handed the frame to the host.
    // Returns true when a BOWS load was rolled back and input can continue.
    bool rollback_failed_load_frame() noexcept;
    // A host that renders DrawLists separately acknowledges successful presentation.
    void acknowledge_load_frame();
    // Owner thread. Consume a committed script exit once, after its persistence succeeds.
    bool take_exit_request();
    std::optional<DialogModalRequest> pending_dialog() const;
    bool complete_dialog(DialogModalToken token, DialogModalResult result);
    bool complete_dialog(DialogModalToken token);
    // Direct 0/15 or retained-producer 1/4; preserve reasons and owned context.
    void set_script_status(std::int32_t status);
    std::optional<std::uint32_t> script_deadline() const noexcept;
    std::optional<std::uint32_t> script_clock() const noexcept;
    // Script/call/FIFO/wait/typed-variable continuation only. No media or Lua rewind.
    RuntimeScriptCheckpoint checkpoint_script_state() const;
    void restore_script_state(const RuntimeScriptCheckpoint& checkpoint);
    // Owning project context only: oldest caller anchors, then live. Requires
    // started/running frames without deadlines or sound waits; no load/replay.
    void restore_script_state(const RuntimeScriptCheckpoint& checkpoint,
                              const std::vector<std::optional<ScriptTag>>& anchors);
    RuntimePlaybackCheckpoint checkpoint_playback_state() const;
    void restore_playback_state(const RuntimePlaybackCheckpoint& checkpoint);
    // Project embedding API; scope operations are not native script call/return.
    void set_variable(std::string_view name, ScriptValue value, VariableTarget target = VariableTarget::main);
    std::optional<ScriptValue> peek_variable(std::string_view name) const;
    void push_variable_scope();
    void pop_variable_scope();
    std::size_t variable_scope_depth() const noexcept;
    // Project-only variable-bank envelope, never a complete engine/save snapshot.
    std::string export_variable_state() const;
    void import_variable_state(std::string_view envelope);
    // Host-origin logs traverse the native-log filter subset; debug bypasses it.
    void write_log(std::int32_t level, std::string_view message);
    const std::deque<LogEntry>& logs() const noexcept;
    std::size_t dropped_logs() const noexcept;
    void clear_logs() noexcept;
    // Explicit ingress including owned handler-command frames, separate from
    // native layer deferred/status restore scheduling.
    bool dispatch_event(const EventRecord& event);
    void enqueue_event(const EventRecord& event);
    std::size_t pump_events(std::size_t budget = 256);
    std::size_t pending_events() const noexcept;
    // A reconstruction provider may not mutate the old owner's queue.
    void clear_events();
    // Standalone callback delivery. Full step_script_frame already calls it
    // internally once; frame-driving hosts must not deliver a second callback.
    void notify_frame();
    void set_click_waiting(bool waiting);
    void notify_debug_skip_out();
    // Real explicit callback delivery. The embedding owns surrounding persistence.
    void notify_before_save(std::string_view file);
    void notify_after_load(std::string_view file);
    // Memory entrypoints have no disk-save/load notification, as in the pinned
    // native Serialize/Deserialize consumers. Disk operations notify once.
    std::string save_to_memory();
    void load_from_memory(std::string_view bytes);
    SlotPublishResult save_story(std::string_view slot_name);
    void load_story(std::string_view slot_name);
    // Project-defined payload/timing; the native input producer is not established.
    void notify_input_event(const std::map<std::string, std::string>& parameters);
    const std::vector<ScriptDiagnostic>& diagnostics() const noexcept;
    const std::vector<ScriptDiagnostic>& warnings() const noexcept;
    std::size_t dropped_warnings() const noexcept;
    const std::optional<CommandObservation>& last_command_observation() const noexcept;
    std::optional<FreeTypeFontStats> resource_font_stats() const;
    VideoServiceStats video_stats() const;
    std::optional<VideoInfo> video_info(std::string_view layer, bool pending = false) const;
    std::optional<VideoInfo> fullscreen_video_info() const;
    // Explicit host resize event, including an unchanged-size WM_SIZE. The
    // initial DrawList observation alone does not position Windows mode3.
    void resize_video_viewport(unsigned width, unsigned height);
    SceneRasterCacheStats scene_raster_cache_stats(bool pending = false) const;
    void clear_scene_raster_cache();
    // Replace context-owned output after the embedding has rebuilt its GPU.
    void recover_gpu_frame();
    std::size_t dropped_diagnostics() const noexcept;
    void clear_diagnostics() noexcept;
private:
    struct Impl;
    void restore_script_state_impl(const RuntimeScriptCheckpoint& checkpoint,
                                  const std::vector<std::optional<ScriptTag>>* anchors);
    std::unique_ptr<Impl> impl_;
    std::vector<std::unique_ptr<Impl>> retired_slot_owners_;
    std::vector<std::shared_ptr<SurfaceCache>> retired_slot_surfaces_;
    struct SlotExecution;
    std::size_t slot_execution_depth_ = 0;
    bool slot_retiring_ = false;
    bool initialize_runtime_owner(bool restore);
    void publish_slot_owner(std::unique_ptr<Impl> candidate);
    void release_retired_slot_owners();
};
}
