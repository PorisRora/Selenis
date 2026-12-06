// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "owned_callback.hpp"
#include "commands.hpp"
#include "layer_commands.hpp"
#include "owned_text.hpp"
#include "font_state.hpp"
#include "font_backend_selection.hpp"
#include "text_metrics.hpp"
#include "text_polygons.hpp"
#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace selenis {
enum class TextTweenConfiguration { in, out, show, hide };
// Independent actual BackLog configuration owner; never aliases Text's banks.
enum class BacklogTweenConfiguration { down_in, down_out, up_in, up_out };
using BacklogTweenBanks = std::array<std::vector<TextAlphaTween>, 4>;
enum class TextPushDisposition { accepted, overflow, cannot_fit };
struct TextLayoutRequest {
    std::string_view message;
    std::string_view data;
    std::uint32_t existing_glyphs = 0;
    std::size_t existing_blocks = 0;
};
struct TextLayoutResult {
    PreparedTextBlock block;
    std::size_t accepted_bytes = 0;
    TextPushDisposition disposition = TextPushDisposition::accepted;
};
// An explicit embedding layout input; never invents font-cache keys or glyphs.
// Called serially, before publication. Views expire when the call returns.
using TextLayoutProvider = std::function<TextLayoutResult(const TextLayoutRequest&)>;
struct FontLayoutGlyph {
    FontGlyph glyph;
    bool advance_only = false;
    double cell_height = 0; // Zero selects the requested size for the plain profile.
    bool color_baked = false;
    bool missing_resource = false; // Exact zero metrics, no drawable; distinct from advancing whitespace.
    std::optional<FontGlyph> emphasis_glyph;
    Color emphasis_tint;
    std::optional<FloatRect> emphasis_solid;
};
using TextFontResolver = std::function<FontLayoutGlyph(char32_t, const FontStyle&)>;
struct TextFontBlockSelection {
    TextFontResolver resolve;
    bool initialized = true;
    // Publish the private font candidate only after this block is accepted.
    // Never stored in a page or archive; empty for a stateless embedding.
    std::function<void()> accept;
    TextFontBlockSelection() = default;
    TextFontBlockSelection(TextFontResolver resolver, bool ready)
        : resolve(std::move(resolver)), initialized(ready) {}
    template<class Resolver, std::enable_if_t<std::is_constructible_v<TextFontResolver, Resolver>, int> = 0>
    TextFontBlockSelection(Resolver&& resolver) : resolve(std::forward<Resolver>(resolver)) {}
};
// Called for each nonempty main/annotation run on a private selection candidate.
// Its returned resolver is consumed synchronously before publication and is
// never stored in page state. It may borrow the candidate: TextLayers keeps
// that object alive until the resolver is destroyed. The FontStyle argument
// itself is a call-only view; retain an owned copy if the resolver needs it.
using TextFontSelector = std::function<TextFontBlockSelection(const FontStyle&, FontBackendSelection&)>;
using TextFontBlockSelector = std::function<TextFontBlockSelection(const FontStyle&)>;
struct TextPageGeometry {
    double width = 640, height = 240, line_spacing = 0;
    Point origin;
};
struct TextCommandOptions {
    bool record_history = true;
    bool queue_overflow = true;
};
// Call-only actual Show/Hide effect qualification. Runtime retains the exact
// calling TextLayers lease and wrapper cell; this is not an archived capability.
struct TextAlphaTransitionEffect {
    TextAssignResult assignment;
    TextOwnerId owner = 0;
    std::uint64_t page_generation = 0;
    bool restore = false;
};
struct MessageRootChange {
    std::string name;
    bool attach = false;
    TextOwnerId owner = 0, previous_owner = 0;
};
struct TextCommandEffects {
    std::optional<std::string> current_message_layer;
    bool glyph_off = false; // Intent for the embedding's real wait-icon owner.
    bool overflowed = false; // Set s.overflowed to Integer 1; never reset here.
    TextPushDisposition disposition = TextPushDisposition::accepted;
    std::size_t accepted_bytes = 0;
    std::optional<ScriptTag> history;
    // Execution order, appended atomically after existing pending work.
    std::vector<ScriptTag> append;
    std::optional<MessageRootChange> root;
    std::optional<std::string> clear_recorded_commands;
};
struct TextLayersLimits {
    OwnedTextLimits owned;
    std::size_t max_stack = 256;
    std::size_t max_stack_bytes = 64 * 1024;
};
using TextTweenBanks = std::map<std::string, std::array<std::vector<TextAlphaTween>, 4>, std::less<>>;
using TextTweenBankPresence = std::map<std::string, std::array<bool, 4>, std::less<>>;
struct TextLayersSnapshot {
    OwnedTextSnapshot text;
    std::vector<std::string> stack; // Oldest first.
    FontState fonts;
    std::map<std::string, bool, std::less<>> layered;
    std::map<std::string, FontBackendSnapshot, std::less<>> backends;
    TextTweenBanks tween_configuration;
    TextTweenBankPresence tween_bank_presence;
};
// Runtime aliases this identity into its owning retained-layer state. The
// strong lease keeps the actual holder alive without putting a Scene pointer
// or callback in the portable logical page.
struct TextWaitIconHolder {
    SceneNodeId root = scene_root;
    // Actual retained-subtree constructor/Clone capability supplied by Runtime.
    // A bare external Scene ID cannot certify an independent holder clone.
    std::function<std::shared_ptr<const TextWaitIconHolder>()> clone;
};
struct TextWaitIconLink {
    std::shared_ptr<const TextWaitIconHolder> holder;
    float holder_width = 0;
};
struct TextWaitIconDraw {
    std::shared_ptr<const TextWaitIconHolder> holder;
    Point origin;
    std::optional<PixelRect> clip;
    std::size_t line_index = 0, block_index = 0;
    std::size_t command_index = 0;
    Affine2D transform; // Actual line/block/holder affine; origin is its translation.
    double opacity = 1; // Actual Block scalar; CPU attachment projects it independently.
};
using TextLinkId = std::uint64_t;
struct TextMessageIdentity {
    std::string id;
    TextOwnerId owner = 0;
    bool layered = false;
};
struct TextLinkCharacters {
    TextLinkId id = 0;
    std::vector<std::uint32_t> characters;
    bool enabled = true;
};
struct TextLinkInfo {
    TextLinkId id = 0;
    ScriptTag event;
    std::vector<std::uint32_t> characters;
    bool enabled = true, hovered = false;
    bool square = false;
};
struct TextLinkInput { TextLinkId id = 0; bool inside = false, activate = false; };
enum class TextLinkEventType { click, rollover, rollout };
struct TextLinkCallbacks {
    OwnedEventCallback click, rollover, rollout;
    TextLinkCallbacks clone() const {
        // Actual constructor copy order; failed later copy retires earlier ones.
        return {click.clone(), rollover.clone(), rollout.clone()};
    }
    bool opaque() const noexcept { return click.opaque() || rollover.opaque() || rollout.opaque(); }
    bool empty() const noexcept { return !click && !rollover && !rollout; }
};
struct TextLinkDispatch {
    TextOwnerId owner = 0;
    TextLinkId link = 0;
    TextLinkEventType type = TextLinkEventType::click;
    ScriptTag event; // Legacy click event when callback is empty.
    OwnedEventCallback callback; // Execution lease, not another target clone.
};
class TextWaitIconEdit final {
public:
    TextWaitIconEdit() = default;
    TextWaitIconEdit(const TextWaitIconEdit&) = delete;
    TextWaitIconEdit& operator=(const TextWaitIconEdit&) = delete;
    TextWaitIconEdit(TextWaitIconEdit&&) noexcept = default;
    TextWaitIconEdit& operator=(TextWaitIconEdit&&) noexcept = default;
    bool valid() const noexcept { return bool(owner_) && bool(data_); }
private:
    friend class TextLayers;
    struct Data;
    std::shared_ptr<const unsigned char> owner_;
    std::shared_ptr<Data> data_;
};
class TextLayersRollback final {
public:
    TextLayersRollback();
    ~TextLayersRollback();
    TextLayersRollback(TextLayersRollback&&) noexcept;
    TextLayersRollback& operator=(TextLayersRollback&&) noexcept;
private:
    friend class TextLayers;
    struct Data;
    std::unique_ptr<Data> data_;
};
class TextLayersCheckpoint {
public:
    bool valid() const noexcept { return bool(owner_) && bool(data_); }
private:
    friend class TextLayers;
    struct Data;
    std::shared_ptr<const unsigned char> owner_;
    std::shared_ptr<const Data> data_;
};

// Bounded prepared-atlas consumers for chgmsg, /chgmsg, print and scein/sceout.
// Runtime owns variable/history/queue/icon effects; this owner owns real glyphs.
class TextLayers final {
public:
    explicit TextLayers(TextLayoutProvider provider = {}, TextLayersLimits limits = {},
                        TextFontResolver fonts = {}, TextPageGeometry geometry = {},
                        TextFontSelector select_font = {},
                        std::shared_ptr<LayerPropertyOwners> properties = {}, FontStyle fresh_font = {});
    ~TextLayers();
    TextLayers(const TextLayers&) = delete;
    TextLayers& operator=(const TextLayers&) = delete;
    TextLayers(TextLayers&&) = delete;
    TextLayers& operator=(TextLayers&&) = delete;
    // Swap complete owning implementations, including callbacks and identity.
    // Both owners must be idle, without an active callback/clear transaction or
    // borrowed timeline reference. External callback targets are not rebound.
    void swap(TextLayers& other) noexcept;
    bool handles(std::string_view command) const noexcept;
    TextCommandEffects apply(const ScriptTag& tag, TextCommandOptions options = {});
    TextLayersRollback stage_rollback() const;
    bool rollback(TextLayersRollback&& token) noexcept;
    std::vector<FontStyle> page_start_fonts() const;
    std::vector<FontStyle> page_start_fonts(std::string_view message) const;
    // Private history-page consumer. Requires an empty selected page and no
    // open text collector; does not clear live glyphs or reset another owner.
    // Seed only an actual empty CURRENT page. A canonical cleared observed
    // shell is permitted; OUT/retired layouts, font leases and epoch remain.
    void restore_page_fonts(const FontStack& fonts);
    bool has_layout_state() const;
    bool continuous_layout_enabled() const noexcept;
    TextLogicalMetrics selected_logical_metrics() const;
    TextWaitIconEdit stage_wait_icon(TextOwnerId owner, std::optional<TextWaitIconLink> link);
    TextWaitIconEdit stage_detach_wait_icon(TextOwnerId owner,
                                          std::shared_ptr<const TextWaitIconHolder> holder);
    bool can_commit_wait_icon(const TextWaitIconEdit& edit) const noexcept;
    bool commit_wait_icon(TextWaitIconEdit&& edit) noexcept;
    bool owner_has_wait_icon(TextOwnerId owner) const noexcept;
    struct OverlayPage { TextOwnerId owner; bool selected; };
    std::vector<OverlayPage> draw_overlay_pages(bool include) const;
    bool owner_ready_for_draw(TextOwnerId owner) const noexcept;
    std::vector<TextWaitIconDraw> owner_wait_icon_draws(TextOwnerId owner) const;
    // Ready the current logical page when required, then enumerate its actual
    // Line/Block/Character geometry. Outgoing pages and wait icons are excluded.
    // False computes the same descriptor from a private Ready/layout candidate
    // for fallible admission, without publishing Ready to the live owner.
    std::shared_ptr<const SceneLogicalEnvelope> owner_logical_envelope(TextOwnerId owner,
                                                                    bool publish_ready = true) const;
    // Re-evaluate all live geometry. A matching preview can retain the installed descriptor.
    std::shared_ptr<const SceneLogicalEnvelope> owner_logical_envelope(TextOwnerId owner, bool publish_ready,
        const std::shared_ptr<const SceneLogicalEnvelope>& installed) const;
    // Real current Text/Line/Block/Glyph logical hierarchy, with inclusive
    // endpoints. Ready is the same producer used by logical bounds and draw.
    bool owner_has_logical_polygon_hierarchy(TextOwnerId owner) const;
    std::vector<TextPolygon> owner_polygons(TextOwnerId owner, Affine2D parent_transform = {},
        Affine2D owner_transform = {}, bool skip_own_transform = false) const;
    std::vector<TextCharacterGeometry> owner_character_geometry(TextOwnerId owner) const;
    // Owning identity/character copies for one Stage cohort; no glyph/font or
    // callback payload copies, and no borrowed state survives a callback.
    std::vector<TextMessageIdentity> message_identities() const;
    bool message_is_current(std::string_view message, TextOwnerId owner, bool layered) const;
    std::vector<TextLinkId> owner_link_identities(TextOwnerId owner) const;
    std::vector<TextLinkCharacters> owner_link_characters(TextOwnerId owner) const;
    std::vector<TextLinkInfo> owner_links(TextOwnerId owner) const;
    // Consumes actual projected/hit character results from the common input
    // producer. A click disables that owner's links before returning its full
    // owning event tag for Runtime's existing event/FIFO route.
    std::vector<ScriptTag> apply_link_input(TextOwnerId owner, const std::vector<TextLinkInput>& input);
    // Explicit typed construction/copy of three handlers on an existing group.
    // Link flag/emphasis updates publish before dispatch; caller invokes after
    // this method returns and rechecks then-live owner identity after callbacks.
    void set_link_callbacks(TextOwnerId owner, TextLinkId link, const TextLinkCallbacks& callbacks);
    bool has_generic_link_callbacks() const noexcept;
    std::vector<TextLinkDispatch> consume_link_input(TextOwnerId owner,
                                                   const std::vector<TextLinkInput>& input);
    void collect_retired(const std::vector<TextOwnerId>& retained);
    void collect_retired(const TextOwnerId* retained, std::size_t count) noexcept;
    // Same actual owner for a serial stop consumer. Do not retain across a
    // provider callback, create/select messages or restore it separately from
    // TextLayers: those operations also require this owner's selection stack.
    OwnedTextTimeline& actual_timeline();
    const OwnedTextTimeline& actual_timeline() const;
    // The stop text dependency: real Ready/cursor/targets, including empty specs.
    TextAssignResult assign_tweens(const std::vector<TextAlphaTween>& specs,
                                 bool preserve_cursor = true);
    void prepare_text();
    TextAdvanceResult advance(std::uint64_t now);
    std::uint32_t selected_text_count() const;
    std::uint32_t selected_cursor() const;
    std::size_t selected_tween_count() const;
    bool was_tween_finished() const;
    bool was_clear_tween_finished() const;
    std::size_t finish_tweens();
    std::vector<TextAlphaTween> tween_configuration(TextTweenConfiguration kind) const;
    // Same show/hide consumer as the fixed scein/sceout tags: Cancel/Ready,
    // then assign every current-message character, without changing selection.
    TextAssignResult transition_alpha(bool restore);
    // Reports the real currently selected receiver affected by this call.
    // Show still targets its then-selected receiver; no old Hide target rewrite.
    TextAlphaTransitionEffect transition_alpha_effect(bool restore);
    // Same actual timeline; reserves text and selection-stack mutations until
    // commit/discard. Runtime stages its other owners before nonthrowing commit.
    OwnedTextClear stage_clear_selected(const std::vector<TextAlphaTween>& clear_specs = {},
        std::shared_ptr<const TextWaitIconHolder> detach_wait_holder = {});
    bool can_commit_clear(const OwnedTextClear& clear) const noexcept;
    bool commit_clear(OwnedTextClear&& clear) noexcept;
    // Actual ordinary display consumer: lazily Ready the captured text owner,
    // including a retained current root, then return its real glyph commands.
    // Does not select that message, consume its cursor or assign animations.
    DrawList owner_draw_list(TextOwnerId owner, unsigned width, unsigned height) const;
    DrawList draw_list(unsigned width, unsigned height, Color clear = {0, 0, 0, 0}) const;
    TextLayersSnapshot snapshot() const;
    void validate_bows_configuration(const std::vector<std::string>& stack,
        const TextTweenBanks& tweens, const TextTweenBankPresence& presence) const;
    void restore_bows_configuration(const std::vector<std::string>& stack,
        const TextTweenBanks& tweens, const TextTweenBankPresence& presence);
    // BOWS restores saved page-start fonts before replaying the current page.
    void restore_bows_fonts(const std::optional<FontStyle>& defaults,
        const std::map<std::string, FontStack, std::less<>>& stacks);
    TextRetainedInventoryBound retained_inventory_bound() const noexcept;
    // Known actual value/layout/font/config/Link metadata plus image leases;
    // opaque callbacks use their declared charge without portable capture gates.
    TextRetainedInventory retained_inventory() const;
    TextLayersCheckpoint export_checkpoint() const;
    // Actual new named owner, not a command replay or an archive roundtrip.
    // False has native default empty providers; true retains source services,
    // copies configuration/hierarchy and transfers source Link group ownership.
    TextMessageIdentity clone_message(std::string_view source, std::string_view destination, bool copy);
    // Actual Clone(true) of the qualified live named receiver, retaining source
    // provider/services and native child/Link effects. No archive or replay.
    std::shared_ptr<TextLayers> fork_owner(TextOwnerId expected_source);
    void restore_checkpoint(const TextLayersCheckpoint& checkpoint);
private:
    friend class PortableTextAccess;
    friend struct RuntimeTextAccess;
    TextLayersRollback stage_rollback_for(const ScriptTag* command) const;
    TextCommandEffects apply_with_rollback(const ScriptTag&, TextCommandOptions, TextLayersRollback*);
    TextMessageIdentity ensure_message(std::string_view name);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

struct PreparedLyc {
    std::string name;
    std::int32_t numeric_id = 0;
    SceneNode node; // Actual owned decoded image or an actual solid rectangle.
    Point anchor; // Native creation default is half the surface dimensions.
    bool filled_surface = false;
};
// Materializes only a root, canonical signed-int ordinary layer. Does not bind,
// replace, update history or mutate Scene; Runtime owns those operations.
// The creation command admits carried x/y/scale/anchor/alpha operands without
// applying them. Ordinary live alpha is consumed by a subsequent lyprop; this
// materializer does not own or serialize the original layer command goal.
PreparedLyc prepare_lyc(const ScriptTag& tag, PngReader reader = {}, ImageLimits limits = {});
using DecodedImageReader = std::function<std::optional<RgbaImage>(std::string_view)>;
// Candidate-backed, numeric hierarchical materializer. Debug-skip creates an
// unloaded wrapper, never a drawable or an automatically usable parent group.
PreparedLyc prepare_lyc_image(const ScriptTag& tag, DecodedImageReader reader = {},
                             ImageLimits limits = {}, bool debug_skip = false);
using SharedImageReader = std::function<std::shared_ptr<const RgbaImage>(std::string_view)>;
// Same candidate-backed materialization, retaining the reader's exact image
// ownership without copying pixels. Null means missing; present pixels are
// checked against ImageLimits before preparing the node.
PreparedLyc prepare_lyc_shared_image(const ScriptTag& tag, SharedImageReader reader = {},
                                    ImageLimits limits = {}, bool debug_skip = false);
} // namespace selenis
