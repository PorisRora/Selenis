// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "font_state.hpp"
#include "general_ease.hpp"
#include "font_cache.hpp"
#include "text_glyph_owner.hpp"
#include <cstdint>
#include <functional>
#include <memory>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {
struct PortableOwnedTextState;
struct PortableTextCaptureBindings;
class PortableImageCapture;
class PortableImageBindings;
using TextOwnerId = std::uint64_t; // Stable within one timeline; zero is invalid.
struct TextCharacterState {
    double left = 0, top = 0, scale_x = 1, scale_y = 1, rotate = 0;
    bool is_identity() const noexcept {
        return left == 0 && top == 0 && scale_x == 1 && scale_y == 1 && rotate == 0;
    }
};
struct PreparedTextGlyph {
    FontGlyph glyph;
    Point pen;
    Color tint;
    Sampling sampling = Sampling::nearest;
    double opacity = 1;
    bool advance_only = false; // Logical character with real metrics and no drawable image.
    bool missing_font = false; // Cold missing-resource character: zero advance, no image.
    // Observed main-character ordinal, including advancing whitespace. Ruby
    // ordinals are interpolated within their main block by MakeDelayTable.
    std::optional<float> tween_ordinal;
    bool ruby_annotation = false;
    std::optional<FontGlyph> emphasis_glyph;
    Color emphasis_tint;
    std::optional<FloatRect> emphasis_solid;
    TextCharacterState birth_character;
    Affine2D layout; // Actual outer Line rotation, before character and bearing.
};
struct MissingFontBlockMetrics { double width = 0, height = 0; };
struct PreparedTextBlock {
    std::vector<PreparedTextGlyph> glyphs;
    std::optional<PixelRect> page_clip;
    std::optional<MissingFontBlockMetrics> missing_font;
};
struct TextGlyphPosition { std::uint32_t id; Point pen; Affine2D layout; };
enum class TextAlphaDirection { from_offset, to_offset };
enum class TextTweenProperty { alpha, left, top, scale_x, scale_y, rotate };
enum class TextTweenTargetKind : std::uint8_t { glyph, block };
using TextTweenEase = GeneralEase;
TextTweenEase parse_text_tween_ease(std::string_view token) noexcept;
struct TextBlockLayout {
    std::uint32_t id = 0;
    std::vector<std::uint32_t> characters; // Actual main cells, then Ruby cells.
    Point origin, absolute_origin;
    double width = 0, height = 0;
};
struct TextBlockReceiverSnapshot {
    TextBlockLayout layout;
    double opacity = 1;
    TextCharacterState character;
};
// Block constructor uses a zero anchor; Glyph keeps its own crop-half anchor.
Affine2D text_block_transform(const TextCharacterState& state);
enum class TextSquareEmphasis { begin, end, cancel };
// Character-local matrix, excluding the layout pen and glyph-child bearing.
// Uses the real image crop's half-size anchor and native degree rotation.
Affine2D text_character_transform(const TextCharacterState& state, const FontGlyph& glyph);
struct TextAlphaTween {
    double delta = -1;
    std::uint32_t duration = 1;
    std::uint32_t glyph_delay = 0;
    TextAlphaDirection direction = TextAlphaDirection::from_offset;
    // Pinned ordinary alpha contract; legacy embedding interpolation remains separate.
    // Observed duration zero holds from through start, then completes at now > start.
    // The legacy embedding contract requires a positive duration.
    bool observed_float_alpha = false;
    TextTweenProperty property = TextTweenProperty::alpha;
    TextTweenEase ease = TextTweenEase::none;
    std::int32_t yoyo = 0;
    bool entire_block = false, random_delay = false;
};
// Actual assignment-time tables, retained with their owning registered work.
// Targets include logical cells skipped by a missing display-child consumer.
struct TextTweenDelayTables {
    std::uint64_t id = 0;
    std::uint32_t configuration_index = 0, cursor = 0;
    TextAlphaTween configuration;
    std::vector<std::uint32_t> main_targets, main_ranks;
    std::vector<std::uint32_t> ruby_targets;
    std::vector<float> ruby_ranks;
    std::vector<std::uint32_t> block_targets, block_ranks, selected_blocks;
    std::vector<std::uint64_t> registrations; // Actual creation/manager order.
};
struct OwnedTextLimits {
    std::size_t max_messages = FontState::maximum_messages;
    std::size_t max_name_bytes = 256;
    std::size_t max_blocks = 1024;
    std::size_t max_glyphs = 2048;
    std::size_t max_tweens = 2048;
    std::size_t max_atlases = 2048;
    std::size_t max_image_bytes = 128 * 1024 * 1024;
    std::size_t max_payload_bytes = 144 * 1024 * 1024;
};
struct OwnedTextStats {
    std::size_t messages = 0, blocks = 0, glyphs = 0, tweens = 0;
    std::size_t atlases = 0, image_bytes = 0, payload_bytes = 0;
    std::size_t retired_owners = 0; // Charged together with named owners.
};
// Call-only retained inventory. Owner metadata excludes immutable image object
// and pixel charges; one common caller catalog charges those actual leases.
struct TextRetainedInventoryBound {
    std::size_t image_lease_slots = 0;
    std::size_t transient_metadata_upper_bound = 0;
};
struct TextRetainedInventory {
    OwnedTextStats counts;
    std::size_t metadata_payload_bytes = 0;
    std::vector<std::shared_ptr<const RgbaImage>> images;
    std::size_t unobserved_children = 0;
    // Helper/result lease and child-identity capacities, not owner metadata.
    std::size_t transient_metadata_bytes = 0;
};
struct OwnedTextGlyphSnapshot {
    std::uint32_t id = 0;
    PreparedTextGlyph prepared;
    double opacity = 1;
    TextCharacterState character;
    bool emphasized = false;
    double square_alpha = 0;
    bool square_pulse = false;
};
struct TextCharacterGeometry {
    std::uint32_t id = 0;
    bool ruby_annotation = false, visible = true;
    DrawQuad quad;
    DrawQuad hit_quad; // Real secondary Link child; independent of draw selection/alpha.
    std::uint32_t hit_threshold = 0; // Native ordinary child default: crop rectangle.
};
struct OwnedTextBlockSnapshot {
    std::uint32_t first_id = 0;
    std::vector<OwnedTextGlyphSnapshot> glyphs;
    std::optional<MissingFontBlockMetrics> missing_font;
};
struct OwnedTextOutgoingSnapshot {
    bool prepared = false;
    std::uint64_t page_generation = 0;
    std::size_t registered_clear_tweens = 0;
    std::vector<OwnedTextBlockSnapshot> blocks;
};
enum class TextPagePhase { current, outgoing };
// Actual staged Project retirement allocation, not a native identifier. The
// original named receiver/root keeps its identity for Clear and Cancel.
// Call-only charge from the actual outer layout candidate. Never archived.
struct TextCloneAdmission { std::size_t reserved_layout_payload_bytes = 0; };
struct TextRetiredPage {
    TextOwnerId owner = 0, source = 0;
    TextPagePhase phase = TextPagePhase::current;
};
struct SelectedTextLayout {
    std::string id;
    TextOwnerId owner_id;
    bool prepared;
    std::uint32_t cursor, next_glyph_id;
    std::size_t block_count, active_tweens;
};
struct OwnedTextMessageSnapshot {
    std::string id;
    bool prepared = false;
    std::uint32_t cursor = 0, next_glyph_id = 0;
    // Retained manager handles still owned by this normal query; global
    // stats separately count finished/query-released manager work as well.
    std::size_t active_tweens = 0;
    std::vector<OwnedTextBlockSnapshot> blocks;
    TextOwnerId owner_id = 0;
    std::optional<OwnedTextOutgoingSnapshot> outgoing;
};
struct OwnedTextSnapshot {
    std::string selected;
    std::optional<std::uint64_t> clock;
    OwnedTextStats stats;
    std::size_t selected_scene_nodes = 0;
    std::vector<OwnedTextMessageSnapshot> messages;
};
struct TextAssignResult {
    std::uint32_t previous_cursor = 0, cursor = 0;
    std::size_t accepted_glyphs = 0, scheduled_tweens = 0;
    bool prepared_changed = false;
};
struct TextAdvanceResult { std::size_t updated_glyphs = 0, finished_tweens = 0; };
struct TextClearResult {
    std::uint32_t previous_cursor = 0, removed_glyphs = 0;
    std::size_t removed_blocks = 0, finished_display_tweens = 0;
    bool already_empty = false;
};
enum class TextReadyPolicy { ordinary, ordinary_observed, geometry_only, invalidate };
// Supplies the actual logical Clear gate and a staged Ready candidate. No live
// Ready or layout mutation is required while preparing a fallible Clear.
struct TextClearPreparation {
    std::optional<bool> logical_current_nonempty;
    std::vector<TextGlyphPosition> ready_positions;
    TextReadyPolicy ready_policy = TextReadyPolicy::ordinary;
    std::vector<TextBlockLayout> actual_blocks;
};
// Reserves a fully validated Ready/geometry candidate. Dropping the edit leaves
// the actual glyph owner and its animations untouched.
class OwnedTextReadyEdit final {
public:
    OwnedTextReadyEdit() = default;
    OwnedTextReadyEdit(const OwnedTextReadyEdit&) = delete;
    OwnedTextReadyEdit& operator=(const OwnedTextReadyEdit&) = delete;
    OwnedTextReadyEdit(OwnedTextReadyEdit&&) noexcept = default;
    OwnedTextReadyEdit& operator=(OwnedTextReadyEdit&&) noexcept = default;
    bool valid() const noexcept { return bool(owner_) && bool(data_); }
    std::size_t candidate_payload_bytes() const noexcept;
private:
    friend class OwnedTextTimeline;
    friend class TextLayers;
    struct Data;
    std::shared_ptr<const unsigned char> owner_;
    std::shared_ptr<Data> data_;
};

// Move-only reservation of a fully staged selected-page clear. Dropping the
// token releases the reservation without changing live text, Scene or clock.
class OwnedTextClear final {
public:
    OwnedTextClear() = default;
    OwnedTextClear(const OwnedTextClear&) = delete;
    OwnedTextClear& operator=(const OwnedTextClear&) = delete;
    OwnedTextClear(OwnedTextClear&&) noexcept = default;
    OwnedTextClear& operator=(OwnedTextClear&&) noexcept = default;
    bool valid() const noexcept { return bool(owner_) && bool(data_); }
    TextClearResult result() const noexcept { return result_; }
    std::size_t candidate_payload_bytes() const noexcept;
    // Real retirement candidates; view expires with the token.
    const std::vector<TextRetiredPage>& retired_pages() const noexcept;
    // View expires on token commit, move, assignment or destruction.
    std::string_view message() const noexcept;
private:
    friend class OwnedTextTimeline;
    friend class TextLayers;
    struct Data;
    std::shared_ptr<const unsigned char> owner_;
    std::shared_ptr<Data> data_;
    TextClearResult result_;
    std::shared_ptr<const void> extension_;
};

class OwnedTextRollback final {
public:
    OwnedTextRollback();
    OwnedTextRollback(OwnedTextRollback&&) noexcept;
    OwnedTextRollback& operator=(OwnedTextRollback&&) noexcept;
    ~OwnedTextRollback();
private:
    friend class OwnedTextTimeline;
    struct Data;
    std::shared_ptr<const unsigned char> owner_;
    std::unique_ptr<Data> data_;
};

class OwnedTextCheckpoint {
public:
    bool valid() const noexcept { return bool(owner_) && bool(data_); }
private:
    friend class OwnedTextTimeline;
    struct Data;
    std::shared_ptr<const unsigned char> owner_;
    std::shared_ptr<const Data> data_;
};

// Original prepared ordinary text owner, not native print/chgmsg/scetween/stop.
// Serial use only. No callbacks or borrowed mutable Scene/image state.
class OwnedTextTimeline final {
public:
    static constexpr std::size_t maximum_payload_bytes = 144 * 1024 * 1024;
    static constexpr std::string_view contract_id = "selenis.owned-text/v1";
    // Creates and selects the empty-ID message with a real empty Scene line.
    explicit OwnedTextTimeline(OwnedTextLimits limits = {},
                               std::shared_ptr<LayerPropertyOwners> properties = {});
    ~OwnedTextTimeline();
    OwnedTextTimeline(const OwnedTextTimeline&) = delete;
    OwnedTextTimeline& operator=(const OwnedTextTimeline&) = delete;
    OwnedTextTimeline(OwnedTextTimeline&&) = delete;
    OwnedTextTimeline& operator=(OwnedTextTimeline&&) = delete;

    void create_message(std::string_view id);
    void select_message(std::string_view id); // Existing only; never auto-create.
    std::string_view selected_message() const noexcept;
    // Traversal of named page metadata only, in the same order as snapshot().
    void visit_draw_pages(const std::function<void(std::string_view,TextOwnerId,bool)>& visitor) const;
    SelectedTextLayout selected_layout() const;
    struct OwnerPageInfo {
        std::optional<std::string_view> name;
        std::uint32_t characters;
        bool prepared;
    };
    std::optional<OwnerPageInfo> owner_page_info(TextOwnerId owner) const noexcept;
    // Pure preview identities. A writable message always revokes its old key.
    struct ChildGeometry { FloatRect bounds; Affine2D transform; };
    std::shared_ptr<const void> preview_state_key(TextOwnerId owner) const;
    void recheck_display_ready(const std::function<void(std::size_t)>& admit);
    bool preview_children_match(TextOwnerId owner,const std::vector<ChildGeometry>& expected) const;
    bool matches_preview(TextOwnerId owner, const std::optional<std::string>& message,
                         const std::shared_ptr<const void>& key, const std::vector<ChildGeometry>& children) const;
    bool matches_preview(TextOwnerId owner,const std::optional<std::string>& name,
                         const std::shared_ptr<const void>& key,const std::vector<ChildGeometry>& children,
                         bool& fixed) const;
    bool capture_preview_children(TextOwnerId owner,std::vector<ChildGeometry>& output) const;
    bool capture_preview_children(TextOwnerId owner,std::vector<ChildGeometry>& output,bool& fixed) const;
    std::uint64_t preview_layout_revision() const noexcept;
    std::uint64_t preview_glyph_revision() const noexcept;
    std::optional<std::string_view> owner_name(TextOwnerId owner) const noexcept;
    std::uint32_t owner_text_count(TextOwnerId owner) const;
    TextOwnerId message_owner(std::string_view id) const;
    // Project ownership bridge. Replaces the named ordinary text owner with a
    // clone and retains the old owner for published roots until collected.
    // Unsupported animation/link state is rejected before mutation.
    // Real value/container and additional typed glyph-child wrapper charge,
    // before effectful child/callback copying. No clone target is invoked.
    std::size_t clone_message_payload_bytes(std::string_view id) const;
    std::size_t clone_message_payload_bytes(std::string_view source,
        std::string_view destination, bool copy) const;
    void clone_message(std::string_view id, TextCloneAdmission admission = {});
    // Real selected message copy/default producer, without replaying print tags.
    // False has an empty glyph hierarchy; true creates actual independent child
    // cells. Link character copying transfers the source's secondary child.
    TextOwnerId clone_message(std::string_view source, std::string_view destination, bool copy,
        TextCloneAdmission admission = {});
    TextGlyphChildren owner_glyph_children(TextOwnerId owner, std::uint32_t character,
                                          TextPagePhase phase = TextPagePhase::current) const;
    std::shared_ptr<LayerPropertyOwners> property_factory() const noexcept;
    void collect_retired(const std::vector<TextOwnerId>& retained) noexcept;
    void collect_retired(const TextOwnerId* retained, std::size_t count) noexcept;
    bool contains_owner(TextOwnerId owner) const noexcept;
    bool owner_prepared(TextOwnerId owner) const;
    bool owner_has_outgoing_page(TextOwnerId owner) const noexcept;
    // Pure actual page epoch, including retained owners. Zero is a valid epoch.
    // Missing owner/phase returns no value without invoking property getters.
    std::optional<std::uint64_t> owner_page_generation(TextOwnerId owner,
        TextPagePhase phase = TextPagePhase::current) const noexcept;
    // Ready one captured live/retained owner without changing selection, clock
    // or cursor. Positions and birth-alpha restoration publish together.
    void prepare_owner(TextOwnerId owner, const std::vector<TextGlyphPosition>& positions = {},
                       bool observed_float_alpha = false);
    OwnedTextReadyEdit stage_prepare_owner(TextOwnerId owner,
        const std::vector<TextGlyphPosition>& positions = {},
        TextReadyPolicy policy = TextReadyPolicy::ordinary,
        const std::vector<TextBlockLayout>& actual_blocks = {});
    bool can_commit_prepare_owner(const OwnedTextReadyEdit& edit) const noexcept;
    bool commit_prepare_owner(OwnedTextReadyEdit&& edit) noexcept;
    bool has_staged_update() const noexcept;
    std::optional<PixelRect> owner_clip(TextOwnerId owner, TextPagePhase phase = TextPagePhase::current) const;
    std::vector<OwnedTextBlockSnapshot> owner_current_blocks(TextOwnerId owner) const;
    std::vector<TextBlockReceiverSnapshot> owner_actual_blocks(TextOwnerId owner,
        TextPagePhase phase = TextPagePhase::current) const;
    // Current real glyph geometry, before parent Scene transformations. Hidden
    // nonpositive-scale characters remain identifiable for link leave state.
    // The actual page clip and affine match the drawing consumer.
    std::vector<TextCharacterGeometry> owner_character_geometry(TextOwnerId owner) const;
    void set_character_emphasis(TextOwnerId owner, const std::vector<std::uint32_t>& ids,
                                bool enabled, double square_alpha = 0);
    // The real secondary character owner retains its pulse when current glyphs
    // move into the outgoing page; Link callback metadata may be retired first.
    void change_square_emphasis(TextOwnerId owner, const std::vector<std::uint32_t>& ids,
                                TextSquareEmphasis action);
    std::size_t owner_drawable_prefix(TextOwnerId owner,
                                      std::optional<std::uint32_t> last_character,
                                      TextPagePhase phase = TextPagePhase::current) const;
    DrawList owner_draw_list(TextOwnerId owner, unsigned width, unsigned height) const;
    // Copies atlases once per input block; pens are absolute prepared positions.
    void append_prepared_block(const PreparedTextBlock& block,
                              const std::vector<TextGlyphPosition>& positions = {});
    // Allocates the undo state before mutation; rollback itself never allocates.
    OwnedTextRollback stage_rollback() const;
    bool rollback(OwnedTextRollback&& token) noexcept;
    void prepare(); // Finalizes prepared positions without consuming the cursor.
    void prepare_observed_alpha(); // Restore ordinary character birth alpha when not Ready.
    // Empty specs still prepare and consume cursor; active handles survive.
    // Independent properties share the same glyph owner and completion map.
    // Observed configurations keep registration order, including repeated
    // properties. Legacy embedding work rejects overlapping property targets.
    TextAssignResult assign_tweens(const std::vector<TextAlphaTween>& specs,
                                  bool preserve_cursor = true);
    // Each newly scheduled batch anchors on its first subsequent advance.
    // Advances all message targets, using an explicit monotonic project clock.
    TextAdvanceResult advance(std::uint64_t now);
    bool was_tween_finished() const;
    // Selected owner's registered clear handles only. Completion does not
    // destroy its outgoing page; ordinary display handles are independent.
    bool was_clear_tween_finished() const;
    std::size_t finish_tweens(); // Selected message, explicit project endpoints.
    std::size_t finish_clear_tweens(); // Sets endpoints; removal occurs in advance.
    std::size_t cancel_tweens(std::vector<TextRetiredPage>* retired = nullptr); // Finishes selected work and invalidates Ready.
    // Stages current/outgoing pages and their actual character/Block work.
    // A logically empty current page preserves any existing outgoing page.
    OwnedTextClear stage_clear_selected(const std::vector<TextAlphaTween>& clear_specs = {},
                                       const TextClearPreparation& preparation = {});
    bool has_staged_clear() const noexcept;
    bool can_commit_clear(const OwnedTextClear& clear) const noexcept;
    // No allocation, callbacks or validation exceptions. False leaves both
    // owner and token unchanged (invalid/foreign token or active mutation).
    bool commit_clear(OwnedTextClear&& clear) noexcept;

    DrawList draw_list(unsigned width, unsigned height, Color clear = {0, 0, 0, 0}) const;
    OwnedTextStats stats() const;
    // Direct actual CURRENT/OUT/named/retired glyph or manager work gate.
    // No virtual/property getter, allocation, provider, Ready or clock.
    bool has_manager_activity() const noexcept;
    // Actual last manager advance; no snapshot, virtual reads or provider calls.
    std::optional<std::uint64_t> manager_clock() const noexcept;
    // Caller precredits this transient bound before requesting owning leases.
    TextRetainedInventoryBound retained_inventory_bound() const noexcept;
    // Samples only stored leases and qualified final CPU property aliases.
    // Unknown custom child/resource graphs are reported without virtual reads.
    TextRetainedInventory retained_inventory() const;
    OwnedTextSnapshot snapshot() const; // Values and shared immutable owned atlases.
    OwnedTextCheckpoint export_checkpoint(
        std::size_t maximum_payload = maximum_payload_bytes) const;
    // Same owner only; restores selection, cursors, targets, clock and preparation.
    // Every mutation/restore stages and validates a complete private Scene first.
    void restore_checkpoint(const OwnedTextCheckpoint& checkpoint,
                            std::size_t maximum_payload = maximum_payload_bytes);
private:
    friend class PortableTextAccess;
    friend class TextLayers;
    enum class UndoScope { selection, contents };
    OwnedTextRollback stage_rollback(UndoScope scope) const;
    bool has_empty_rollback_scene() const noexcept;
    enum class ClonedRootSelection { keep, select };
    void clone_message_with_layout(std::string_view id,
        const std::function<std::size_t(std::size_t)>& reserve_layout,
        ClonedRootSelection selection = ClonedRootSelection::keep);
    // The live selection owner supplies actual block attachments. This hook
    // runs after each real block's glyph children and before destination
    // publication; it is not a generic persisted completion recipe.
    using CloneBlockOrder = std::map<TextPagePhase, std::vector<std::vector<std::uint32_t>>>;
    TextOwnerId clone_message_impl(std::string_view source, std::string_view destination, bool copy,
        const CloneBlockOrder& blocks,
        const std::function<void(TextPagePhase, std::size_t)>& after_block,
        TextCloneAdmission admission = {});
    // Cross-container true copy used only by the real TextLayers producer.
    // Source and destination retain their own combined layout reservations.
    std::size_t clone_owner_payload_bytes_to(const OwnedTextTimeline& destination, TextOwnerId source) const;
    TextOwnerId clone_owner_to(OwnedTextTimeline& destination, TextOwnerId source,
        const CloneBlockOrder& blocks,
        const std::function<void(TextPagePhase, std::size_t)>& after_block,
        TextCloneAdmission source_admission, TextCloneAdmission destination_admission);
    // Preview the current Block receivers without copying the outgoing page or
    // mutating the current page's layout and tween registrations.
    std::vector<TextBlockReceiverSnapshot> preview_actual_blocks(TextOwnerId owner,
        const std::vector<TextBlockLayout>& layouts) const;
    struct LogicalCharacter {
        const PreparedTextGlyph* input = nullptr;
        const TextCharacterState* character = nullptr;
        const LayerOwnedChild* child = nullptr;
    };
    // Dense current-page IDs, borrowed only until the next mutation. TextLayers
    // consumes them during its serial envelope query before publishing Ready.
    std::vector<LogicalCharacter> borrow_logical_characters(TextOwnerId owner) const;
    PortableOwnedTextState export_portable_state(PortableImageCapture& images,
                                                PortableTextCaptureBindings& captured) const;
    std::map<std::uint64_t, TextOwnerId> import_portable_state(
        const PortableOwnedTextState& state, const PortableImageBindings& images, std::uint32_t archive_version);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace selenis
