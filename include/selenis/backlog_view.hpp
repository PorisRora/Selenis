// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "backlog.hpp"
#include "contracts.hpp"
#include "render_types.hpp"
#include "scene.hpp"
#include "text_polygons.hpp"
#include "layer_property_owner.hpp"
#include <cstdint>
#include <functional>
#include <optional>
#include <utility>

namespace selenis {
class TextLayers;
struct BacklogActualTextTemplate;
struct BacklogActualRowConsumer;
enum class BacklogViewMode { pages, scroll };
struct BacklogViewOptions {
    BacklogViewMode mode = BacklogViewMode::pages;
    PixelRect viewport{0, 0, 640, 240};
    float margin_top = 0, margin_middle = 0, margin_bottom = 0;
};
struct BacklogVoiceRegion {
    FloatRect bounds; // Actual link geometry in page coordinates.
    ScriptTag voice; // Captured full voice block; not a guessed audio filename.
    // Exact actual character hit affine/cell; legacy standalone callers may
    // still supply only their explicit rectangular hit region.
    std::optional<TextPolygon> polygon;
    std::optional<Affine2D> hit_inverse;
    FloatRect hit_bounds{0, 0, 0, 0};
    std::optional<PixelRect> hit_clip;
    std::uint64_t link = 0; // Actual Text5 Link ID; enabled remains owned only by Text.
};
// Real current-character identities captured while history tags are replayed.
// These are data references for rebuilding hits, never callback capabilities.
struct BacklogVoiceSpan {
    std::uint32_t first = 0, last = 0;
    ScriptTag voice;
};
struct BacklogRenderedPage {
    std::vector<DrawQuad> commands;
    double logical_height = 0; // Actual Ready/layout height, independent of Surface dimensions.
    std::vector<BacklogVoiceRegion> voices;
    std::shared_ptr<const SceneLogicalEnvelope> logical_envelope; // Actual private Ready owner.
    std::vector<TextPolygon> polygons;
    std::shared_ptr<TextLayers> owner; // Actual lazily materialized Text receiver.
    std::uint64_t message = 0; // Local to owner; never compared across containers.
    std::vector<BacklogVoiceSpan> voice_spans;
    std::uint64_t page_generation = 0; // Actual current page Clear epoch.
};
struct BacklogPageBuildRequest {
    std::size_t index = 0;
    BacklogViewMode mode = BacklogViewMode::pages;
    PixelRect viewport;
};
// The embedding builds on a private TextLayers owner with the actual template,
// recorded start_fonts and captured text tags. Its output owns immutable glyph
// images and link geometry; callbacks/Lua/history effects are not replayed.
using BacklogPageBuilder = std::function<BacklogRenderedPage(const BacklogPage&, const BacklogPageBuildRequest&)>;
struct BacklogVoiceRequest {
    std::uint64_t session = 0;
    std::size_t page = 0;
    ScriptTag voice;
    // Keeps the exact row alive across protected audio dispatch. Runtime also
    // checks its current View/root/generation; an archive never transports this.
    std::shared_ptr<TextLayers> owner;
    std::uint64_t message = 0;
    std::uint64_t page_generation = 0;
    std::uint64_t link = 0;
};
struct BacklogViewPageSnapshot {
    BacklogPage source;
    BacklogRenderedPage rendered;
    float offset = 0, height = 0;
    bool materialized = false;
};
// Owning process-local capture, not a wire schema. S maps each distinct actual
// TextLayers container through Text5 and the shared image catalog, then supplies
// rebuilt rendered rows on isolated import. Geometry caches are not authorities.
struct BacklogViewSnapshot {
    BacklogViewOptions options;
    std::shared_ptr<const BacklogActualTextTemplate> actual_template;
    std::vector<BacklogViewPageSnapshot> pages;
    std::size_t selected = 0;
    std::uint64_t session = 0;
    float top = 0, scroll_minimum = 0;
    bool active = false;
};
// Trusted joint admission of actual row/template Text, retained work, font/wait,
// View metadata and old/new ownership peak. It runs before candidate row copies;
// the existing Text authority supplies charges, not a second pixel/work ledger.
using BacklogViewAdmission = std::function<void(const BacklogViewSnapshot&)>;
struct BacklogViewLimits {
    std::size_t max_commands = 16384;
    std::size_t max_voice_regions = 4096;
    std::size_t max_retained_image_bytes = 128 * 1024 * 1024;
    std::size_t max_logical_objects = 65536;
    std::size_t max_pages = BacklogStore::maximum_pages;
    // Only the actual retirement wrapper storage. Property values/resources
    // are already charged by the common property authority. Includes growth peak.
    std::size_t max_position_edit_metadata_bytes = 256 * 1024;
};

// Owns the ordinary page/scroll consumer. Runtime owns menu status restoration,
// Scene attachment, the TextLayers builder and CommandSeplay(force=true).
class BacklogView final {
public:
    explicit BacklogView(BacklogPageBuilder builder, BacklogViewLimits limits = {},
        std::shared_ptr<const BacklogActualTextTemplate> actual_template = {});
    const std::shared_ptr<const BacklogActualTextTemplate>& actual_template() const noexcept {
        return actual_template_;
    }
    BacklogView(const BacklogView&) = delete;
    BacklogView& operator=(const BacklogView&) = delete;
    bool enter(const BacklogStore& store, BacklogViewOptions options = {});
    // No builder, Ready, clock tick or tag replay. This capture owns the real
    // row receiver leases; actual Text5 export retains its own unsupported gates.
    BacklogViewSnapshot snapshot() const;
    // Returns an isolated candidate. Main qualifies the actual imported Scene
    // bank/root and binds its position before one joint Runtime publication.
    // No mutation of this View or any imported Text receiver occurs here.
    static std::shared_ptr<BacklogView> prepare_snapshot(BacklogPageBuilder builder,
        const BacklogViewSnapshot& snapshot, BacklogViewAdmission admit,
        BacklogViewLimits limits = {});
    // Rebuild changed captured pages using this ordinary template. Preserve the
    // current scroll position (within the new range), invalidate old voice hits,
    // and publish only after every new page/layout has succeeded. An active
    // supplied-Text page View instead retains its captured Enter sources.
    bool refresh(const BacklogStore& store);
    void leave();
    bool active() const noexcept { return active_; }
    std::uint64_t session() const noexcept { return session_; }
    BacklogViewMode mode() const noexcept { return options_.mode; }
    const BacklogViewOptions& options() const noexcept { return options_; }
    std::size_t size() const noexcept { return pages_.size(); }
    // In page mode, older wins; newer at the newest page requests exit. No
    // implicit Enter/Leave or script caret transition is hidden in this query.
    bool execute(bool older, bool newer);
    // Actual page-mode display receiver. Binding is pure capability setup,
    // also used after isolated import; it never invokes Enter or replays history.
    void bind_actual_row_consumer(std::shared_ptr<BacklogActualRowConsumer> consumer);
    // Bind the actual inherited position property, not another scroll state.
    // Embedding keeps this property alive and publishes its Scene projection.
    void bind_position(LayerPropertyView owner, std::shared_ptr<LayerPropertyOwners> properties);
    // Pure owning query. The embedding must explicitly choose the actual bank
    // in its producer before preparation; drawing/input never change a binding.
    LayerPropertyView bound_position() const noexcept { return position_; }
    // No property/callback copies and no allocation. Counts actual vector
    // capacity only, without charging property values a second time.
    std::size_t position_edit_metadata_bytes() const noexcept;
    void retire_position_edits() noexcept;
    // Actual retained View wrappers/capacities, read without snapshot copies.
    // Checked arithmetic may throw on overflow; shared Text/property/template/
    // image/service graphs and opaque callback targets use common owner ledgers.
    std::size_t retained_metadata_bytes() const;
    void set_top(float top);
    void scroll_by(float delta);
    void set_margins(float top, float middle, float bottom);
    float top() const;
    float scroll_minimum() const noexcept { return scroll_minimum_; }
    std::pair<std::int32_t, std::int32_t> display_pages() const noexcept;
    std::optional<float> page_offset(std::size_t index) const noexcept;
    std::optional<std::string> annotation(std::size_t index) const;
    DrawList draw_list(unsigned width, unsigned height) const;
    std::vector<DrawQuad> draw_quads() const;
    // Composed actual Ready objects for the current visible pages. A builder
    // without logical geometry remains valid for standalone drawing, but cannot
    // provide a truthful Scene intermediate-envelope consumer.
    std::vector<SceneLogicalEnvelopeObject> logical_objects() const;
    // One ordinary key-1 release decision hit. Shared effective input, including
    // key-1 fallback/override, is supplied by Runtime; queries do not consume it.
    std::optional<BacklogVoiceRequest> pick_voice(const InputSnapshot& input,
                                                 Affine2D stage_transform = {}) const;
    bool accepts(const BacklogVoiceRequest& request) const noexcept;
    std::size_t materialized_pages() const noexcept;
    // Runtime calls this from its normal frame/scroll owner before drawing.
    // Metadata-only captured pages are built when visible and retired on exit.
    void prepare_visible();
private:
    struct Page { BacklogPage source; BacklogRenderedPage rendered; float offset = 0; bool materialized = false; float height = 0; };
    struct Placement { std::vector<float> offsets; float minimum = 0; };
    static void validate_options(const BacklogViewOptions& options);
    void invalidate_actual_rows() noexcept;
    static Placement place_pages(const std::vector<Page>& pages, const BacklogViewOptions& options);
    float translation(std::size_t index) const noexcept;
    void prepare_visible_pages(std::vector<Page>& pages, const BacklogViewOptions& options,
                               std::size_t selected, float top) const;
    void validate_pages(const std::vector<Page>& pages, const BacklogViewOptions& options) const;
    float current_top() const noexcept;
    void publish_top(float top);
    BacklogPageBuilder builder_;
    std::shared_ptr<const BacklogActualTextTemplate> actual_template_;
    std::shared_ptr<BacklogActualRowConsumer> actual_rows_;
    BacklogViewLimits limits_;
    BacklogViewOptions options_;
    std::vector<Page> pages_;
    std::size_t selected_ = 0;
    std::uint64_t session_ = 0;
    float top_ = 0, scroll_minimum_ = 0;
    bool active_ = false, building_ = false;
    LayerPropertyView position_;
    std::shared_ptr<LayerPropertyOwners> properties_;
    std::vector<LayerPropertyEdit> retired_positions_;
};
} // namespace selenis
