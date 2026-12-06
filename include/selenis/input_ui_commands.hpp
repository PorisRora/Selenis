// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "backlog_view.hpp"
#include "text_layers.hpp"
#include <map>
#include <optional>

namespace selenis {
struct BacklogMenuRequest {
    ScriptTag store_configuration;
    std::optional<std::string> message_layer, icon_layer;
    std::optional<std::vector<std::string>> hide_layers;
};
BacklogMenuRequest parse_backlog_menu_request(const ScriptTag& tag);
enum class BacklogLayerQuery { page_size, display_minimum, display_maximum, scroll_minimum,
                              page_annotation, page_offset };
struct BacklogLayerRequest {
    std::optional<std::string> id, write, include_font;
    std::optional<bool> bind;
    bool clear = false;
    std::optional<std::int32_t> page;
    std::optional<float> margin_top, margin_middle, margin_bottom;
    std::map<BacklogLayerQuery, std::string> outputs;
};
// Exact official field names; query values are main-variable names. The signed
// page operand selects annotation/offset queries and never changes navigation.
BacklogLayerRequest parse_backlog_layer_request(const ScriptTag& tag);

enum class BacklogFontBaselineScope : std::uint8_t {
    unsupported = 0, project_full_stack = 1, preserve_receiver_font = 2, supplied_history_deque = 3
};
struct BacklogTextTemplate {
    TextLayoutProvider layout;
    TextFontResolver font;
    TextFontSelector select_font;
    TextPageGeometry geometry;
    FontStack fonts;
    std::shared_ptr<LayerPropertyOwners> properties;
    FontStyle fresh_font;
};
// Replay into a fresh private TextLayers owner. Actual Ready glyph/character
// geometry and logical metrics supply drawing, voice regions and scroll height.
// Audio, script handlers, history writes and message publication are excluded.
BacklogRenderedPage build_backlog_text_page(const BacklogPage& source,
    const BacklogPageBuildRequest& request, const BacklogTextTemplate& text_template);
// Actual isolated row producer; the receiver must already be clear. Native
// child-Clone/clear prefix effects belong to the embedding before this call.
BacklogRenderedPage replay_backlog_text_into(std::shared_ptr<TextLayers> receiver,
    const BacklogPage& source, const BacklogPageBuildRequest& request, const FontStack& fallback_fonts,
    BacklogFontBaselineScope baseline);
// Import/frame projection of an actual row: nonempty CURRENT must be Ready;
// a real empty unprepared CURRENT may still draw the same receiver's OUT.
// No tag replay, Ready,
// Finish, assignment, clock anchoring, provider or font selection is performed.
BacklogRenderedPage project_backlog_text_page(std::shared_ptr<TextLayers> receiver,
    TextOwnerId message, const BacklogPageBuildRequest& request, double logical_height,
    const std::vector<BacklogVoiceSpan>& voices);
// The single actual template owner. S maps shadow and its local message through
// the same canonical Text5 container map as built/retired rows, and maps both
// position cells through the existing actual Scene/property alias graph.
struct BacklogActualTextTemplate {
    std::shared_ptr<TextLayers> shadow;
    TextOwnerId message = 0;
    LayerPropertyView current, pending;
    std::shared_ptr<LayerPropertyOwners> commonprops;
    bool current_only = true;
    BacklogTweenBanks directional;
    // Actual recorded pages keep their supplied-deque scope separately;
    // Project full stacks never silently become native selected suffixes.
    BacklogFontBaselineScope font_baseline = BacklogFontBaselineScope::unsupported;
};
void validate_backlog_actual_template(const BacklogActualTextTemplate& value);
// Trusted actual producer supplied by U/Main: real retained source/fork/clear/
// passed-receiver Build/Assign in the qualified native/project scope. The binder
// never guesses Clone, Reset or animation direction from View mode/phase.
using BacklogActualPageProducer = std::function<BacklogRenderedPage(
    const BacklogActualTextTemplate&, const BacklogPage&, const BacklogPageBuildRequest&)>;
BacklogPageBuilder bind_backlog_actual_template(
    std::shared_ptr<const BacklogActualTextTemplate> value, BacklogActualPageProducer producer);
// Uses the exact reconstructed owning template for future lazy pages. An
// ordinary fonts-only builder is not a substitute for this advanced consumer.
std::shared_ptr<BacklogView> prepare_backlog_actual_view(const BacklogViewSnapshot& state,
    BacklogActualPageProducer producer, BacklogViewAdmission admit, BacklogViewLimits limits = {});
struct PreparedBacklogRecordedPage {
    BacklogPage page; // Keeps existing Project full start_fonts metadata.
    // nullopt = legacy/Project origin. Engaged empty = real captured empty
    // deque (including includefont=false). Engaged nonempty = already-selected
    // true baseline suffix, in natural original stack order. Never recut it.
    // Same canonical page.native_fonts trailing field supplied by Main/C.
    BacklogFontBaselineScope baseline = BacklogFontBaselineScope::unsupported;
};
PreparedBacklogRecordedPage prepare_backlog_recorded_page(const BacklogPage& source,
    const FontStack& actual_selected_history_deque, bool include_font);

struct BacklogActualRowConsumer {
    std::shared_ptr<const BacklogActualTextTemplate> text_template;
    std::shared_ptr<TextLayers> receiver;
    TextOwnerId message = 0;
    std::function<bool()> recheck;
    // Mandatory pure Runtime-qualified encoded-text preparation. View keeps
    // raw owning history and complete voice tags; isolated import never calls it.
    std::function<PreparedBacklogRecordedPage(const BacklogPage&)> prepare_page;
};
enum class BacklogActualRowOperation : std::uint8_t { enter, older, newer };
BacklogRenderedPage produce_backlog_actual_row_into(const BacklogActualTextTemplate& value,
    std::shared_ptr<TextLayers> receiver, TextOwnerId message, BacklogActualRowOperation operation,
    const PreparedBacklogRecordedPage& page, const BacklogPageBuildRequest& request,
    const std::function<bool()>& recheck,
    const std::function<void()>& publish_selection_after_clear = {});
void clear_backlog_actual_leave(const BacklogActualTextTemplate& value,
    const std::shared_ptr<TextLayers>& receiver, TextOwnerId message,
    const std::function<bool()>& recheck);

// recheck: mandatory pure actual receiver/local-owner/bank/cell/root/Runtime
// generation qualification; caller may allow staged Text during precommit check.
// publish_selection_after_clear: navigation only, mandatory pure/noallocation/
// noexcept publication of the SAME existing View.selected_ to the caller's
// already-qualified target. Enter does not invoke it. Build failure preserves
// completed Clear and this selected-index prefix. No second index/scheduler.
// BacklogView supplies its own internal hook from selected_. Main only binds
// the trusted receiver/recheck capability; it never publishes a second index.
// Each View copies the capability shell while sharing the real Text leases.
// Leave clears up_out then caller releases only BackLog's display Text lease;
// actual Text manager/Scene/external leases determine OUT survival.

} // namespace selenis
