// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/backlog_view.hpp"
#include "selenis/layer_hit.hpp"
#include "selenis/text_layers.hpp"
#include "selenis/input_ui_commands.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
bool rectangle_contains(FloatRect bounds, Point p) noexcept {
    return bounds.width > 0 && bounds.height > 0 && p.x >= bounds.x && p.y >= bounds.y
        && p.x < bounds.x + bounds.width && p.y < bounds.y + bounds.height;
}
bool same_tag(const ScriptTag& a, const ScriptTag& b) noexcept {
    return a.name == b.name && a.parameters == b.parameters && a.source == b.source && a.line == b.line
        && a.loader_lua_complete == b.loader_lua_complete && a.event_handler_command == b.event_handler_command
        && a.string_charset == b.string_charset;
}
bool same_bounds(const std::optional<FloatRect>& a, const std::optional<FloatRect>& b) noexcept {
    return bool(a) == bool(b) && (!a || (a->x == b->x && a->y == b->y && a->width == b->width && a->height == b->height));
}
bool same_page(const BacklogPage& a, const BacklogPage& b) noexcept {
    return a.annotation == b.annotation && a.start_fonts == b.start_fonts && a.native_fonts == b.native_fonts && same_bounds(a.logical_bounds, b.logical_bounds)
        && a.tags.size() == b.tags.size() && std::equal(a.tags.begin(),a.tags.end(),b.tags.begin(),same_tag);
}
void validate_voice(const BacklogVoiceRegion& region) {
    validate_tag(region.voice);
    if (region.voice.name != "voice") throw std::invalid_argument("backlog link requires captured voice tag");
    const auto& box = region.bounds;
    for (const auto number : {box.x, box.y, box.width, box.height})
        if (!std::isfinite(number) || std::abs(number) > 1e6)
            throw std::invalid_argument("backlog voice geometry exceeds coordinate bound");
    if (box.width < 0 || box.height < 0) throw std::invalid_argument("negative backlog voice extent");
    if (region.polygon) validate_text_polygon(*region.polygon);
    if (region.hit_inverse) {
        validate_affine(*region.hit_inverse);
        for (const auto number : {region.hit_bounds.x, region.hit_bounds.y, region.hit_bounds.width, region.hit_bounds.height})
            if (!std::isfinite(number) || std::abs(number) > 1e6) throw std::invalid_argument("history hit requires bounded child geometry");
        if (region.hit_bounds.width <= 0 || region.hit_bounds.height <= 0)
            throw std::invalid_argument("history hit requires positive child dimensions");
    }
}
void validate_private_history_row(const BacklogRenderedPage& row, const BacklogActualRowConsumer& consumer) {
    if (!row.owner || row.owner == consumer.receiver || row.owner == consumer.text_template->shadow
        || !row.message || row.owner->actual_timeline().property_factory() != consumer.text_template->commonprops
        || row.owner->actual_timeline().message_owner(row.owner->actual_timeline().selected_message()) != row.message
        || row.owner->actual_timeline().owner_page_generation(row.message)
            != std::optional<std::uint64_t>(row.page_generation)
        || !row.owner->owner_ready_for_draw(row.message))
        throw std::logic_error("actual history measurement needs its distinct qualified Ready row");
    if (!std::isfinite(row.logical_height) || row.logical_height < 0 || row.logical_height > 1e6
        || row.logical_height != row.owner->selected_logical_metrics().height)
        throw std::logic_error("actual history measurement differs from its Ready logical metric");
}
class BuildGuard {
public:
    explicit BuildGuard(bool& value) : value_(value) {
        if (value_) throw std::logic_error("backlog view builder is not reentrant");
        value_ = true;
    }
    ~BuildGuard() { value_ = false; }
private:
    bool& value_;
};
}

BacklogView::BacklogView(BacklogPageBuilder builder, BacklogViewLimits limits,
        std::shared_ptr<const BacklogActualTextTemplate> actual_template)
    : builder_(std::move(builder)), actual_template_(std::move(actual_template)), limits_(limits) {
    if (actual_template_) validate_backlog_actual_template(*actual_template_);
    if (!builder_) throw std::invalid_argument("backlog view requires an actual page builder");
    if (!limits_.max_commands || limits_.max_commands > 65536
        || !limits_.max_voice_regions || limits_.max_voice_regions > 16384
        || !limits_.max_retained_image_bytes || limits_.max_retained_image_bytes > 256 * 1024 * 1024
        || !limits_.max_logical_objects || limits_.max_logical_objects > 65536
        || !limits_.max_pages || limits_.max_pages > BacklogStore::maximum_pages)
        throw std::invalid_argument("invalid backlog view limits");
}
BacklogViewSnapshot BacklogView::snapshot() const {
    if (building_) throw std::logic_error("backlog capture during builder mutation is unsupported");
    if (active_ && actual_rows_
        && (selected_ >= pages_.size() || !pages_[selected_].materialized))
        throw std::logic_error("actual backlog capture cannot hide an unfinished row producer prefix");
    BacklogViewSnapshot result;
    result.options = options_; result.actual_template = actual_template_;
    result.selected = selected_; result.session = session_;
    result.top = current_top(); result.scroll_minimum = scroll_minimum_; result.active = active_;
    result.pages.reserve(pages_.size());
    for (const auto& page : pages_)
        result.pages.push_back({page.source, page.rendered, page.offset, page.height, page.materialized});
    return result;
}
std::shared_ptr<BacklogView> BacklogView::prepare_snapshot(BacklogPageBuilder builder,
        const BacklogViewSnapshot& state, BacklogViewAdmission admit, BacklogViewLimits limits) {
    if (!admit) throw std::invalid_argument("backlog import requires joint actual-owner admission");
    auto result = std::make_shared<BacklogView>(std::move(builder), limits, state.actual_template);
    validate_options(state.options);
    if (state.pages.size() > limits.max_pages)
        throw std::length_error("backlog imported page count exceeds view bound");
    if (!std::isfinite(state.top) || std::abs(state.top) > 1e6
        || !std::isfinite(state.scroll_minimum) || state.scroll_minimum > 0
        || std::abs(state.scroll_minimum) > 1e6)
        throw std::invalid_argument("backlog imported position is not bounded");
    if (state.active ? (state.pages.empty() || state.selected >= state.pages.size() || !state.session)
                     : (!state.pages.empty() || state.selected || state.scroll_minimum))
        throw std::invalid_argument("backlog imported selection/active state is inconsistent");
    // The admission callback uses exact candidate Text values already admitted
    // by the isolated Text5 import; it may reject, but has no publication role.
    admit(state);
    BacklogSnapshot history;
    history.pages.reserve(state.pages.size());
    result->pages_.reserve(state.pages.size());
    for (const auto& row : state.pages) {
        history.pages.push_back(row.source);
        if (!std::isfinite(row.height) || row.height < 0 || row.height > 1e6
            || !std::isfinite(row.offset) || std::abs(row.offset) > 1e6)
            throw std::invalid_argument("backlog imported row placement is not bounded");
        if (row.source.logical_bounds && row.height != static_cast<float>(row.source.logical_bounds->height))
            throw std::invalid_argument("backlog imported captured height differs from actual history");
        if (row.materialized) {
            if (!row.rendered.owner || !row.rendered.message
                || !row.rendered.owner->actual_timeline().contains_owner(row.rendered.message)
                || (state.actual_template && row.rendered.owner->actual_timeline().property_factory()
                    != state.actual_template->commonprops)
                || row.rendered.owner->actual_timeline().owner_page_generation(row.rendered.message)
                    != std::optional<std::uint64_t>(row.rendered.page_generation))
                throw std::invalid_argument("backlog import needs its exact Ready Text5 row receiver");
            if (!row.source.logical_bounds && row.height != static_cast<float>(row.rendered.logical_height))
                throw std::invalid_argument("backlog imported row height differs from actual receiver");
            if (!row.rendered.voices.empty() && row.rendered.voice_spans.empty())
                throw std::logic_error("legacy rectangle-only voice rows have no portable character-span consumer");
        } else if (!row.source.logical_bounds || row.rendered.owner || row.rendered.message
            || !row.rendered.commands.empty() || !row.rendered.voices.empty()
            || row.rendered.logical_envelope || !row.rendered.polygons.empty() || !row.rendered.voice_spans.empty()
            || row.rendered.page_generation) {
            throw std::invalid_argument("backlog unbuilt row contains a fabricated receiver or caches");
        }
        auto rendered = row.materialized ? project_backlog_text_page(row.rendered.owner, row.rendered.message,
            {result->pages_.size(), state.options.mode, state.options.viewport}, row.rendered.logical_height,
            row.rendered.voice_spans) : BacklogRenderedPage{};
        result->pages_.push_back({row.source, std::move(rendered), row.offset, row.materialized, row.height});
    }
    BacklogStore source_validation;
    source_validation.restore_snapshot(history);
    const auto placement = place_pages(result->pages_, state.options);
    if (state.active && placement.minimum != state.scroll_minimum)
        throw std::invalid_argument("backlog imported scroll minimum differs from actual placement");
    for (std::size_t i = 0; i < result->pages_.size(); ++i)
        if (result->pages_[i].offset != placement.offsets[i])
            throw std::invalid_argument("backlog imported page offset differs from actual placement");
    result->validate_pages(result->pages_, state.options);
    result->options_ = state.options; result->selected_ = state.selected; result->session_ = state.session;
    result->top_ = state.top; result->scroll_minimum_ = state.scroll_minimum; result->active_ = state.active;
    // Every visible built row is required. We never materialize a missing row
    // during import (that would replay history and overwrite saved work).
    const auto visible = result->display_pages();
    if (visible.first >= 0) for (auto i = visible.first; i <= visible.second; ++i)
        if (!result->pages_[static_cast<std::size_t>(i)].materialized)
            throw std::invalid_argument("backlog imported visible row has no captured actual receiver");
    // Final exact cache capacities are admitted again before handing a private
    // candidate to Main. No actual Text state has changed during projection.
    admit(result->snapshot());
    return result;
}
void BacklogView::validate_options(const BacklogViewOptions& options) {
    if (options.mode != BacklogViewMode::pages && options.mode != BacklogViewMode::scroll)
        throw std::invalid_argument("invalid backlog view mode");
    const auto& viewport = options.viewport;
    if (viewport.width <= 0 || viewport.height <= 0 || viewport.width > 8192 || viewport.height > 8192
        || std::abs(std::int64_t(viewport.x)) > 1e6 || std::abs(std::int64_t(viewport.y)) > 1e6)
        throw std::invalid_argument("backlog requires a positive bounded viewport");
    for (const auto margin : {options.margin_top, options.margin_middle, options.margin_bottom})
        if (!std::isfinite(margin) || std::abs(margin) > 1e6)
            throw std::invalid_argument("backlog margin requires bounded finite float");
}
BacklogView::Placement BacklogView::place_pages(const std::vector<Page>& pages,
    const BacklogViewOptions& options) {
    Placement result;
    result.offsets.reserve(pages.size());
    float cursor = options.margin_top;
    for (std::size_t index = 0; index < pages.size(); ++index) {
        result.offsets.push_back(cursor - (pages[index].source.logical_bounds ? static_cast<float>(pages[index].source.logical_bounds->y) : 0));
        cursor += pages[index].height;
        if (index + 1 < pages.size()) cursor += options.margin_middle;
        if (!std::isfinite(cursor) || std::abs(cursor) > 1e6)
            throw std::length_error("backlog logical scroll range exceeds project bound");
    }
    cursor += options.margin_bottom;
    if (!std::isfinite(cursor) || std::abs(cursor) > 1e6)
        throw std::length_error("backlog logical scroll range exceeds project bound");
    result.minimum = std::min(0.0f, static_cast<float>(options.viewport.height) - cursor);
    return result;
}
void BacklogView::bind_actual_row_consumer(std::shared_ptr<BacklogActualRowConsumer> consumer) {
    if (building_) throw std::logic_error("actual backlog binding during row production is unsupported");
    if (!consumer || !consumer->text_template || !consumer->receiver || !consumer->message
        || !consumer->recheck || !consumer->prepare_page || !consumer->recheck()
        || consumer->text_template != actual_template_)
        throw std::invalid_argument("actual backlog binding lacks its same owning template/receiver qualification");
    validate_backlog_actual_template(*consumer->text_template);
    if (consumer->receiver->actual_timeline().property_factory() != consumer->text_template->commonprops
        || consumer->receiver->actual_timeline().message_owner(
            consumer->receiver->actual_timeline().selected_message()) != consumer->message)
        throw std::invalid_argument("actual backlog display receiver is outside its common property/selected owner authority");
    if (options_.mode != BacklogViewMode::pages)
        throw std::logic_error("supplied-Text page consumer cannot replace independent scroll row producers");
    if (active_ && selected_ < pages_.size() && pages_[selected_].materialized
        && (pages_[selected_].rendered.owner != consumer->receiver
            || pages_[selected_].rendered.message != consumer->message))
        throw std::invalid_argument("imported actual display binding differs from the captured selected row");
    // The capability shell belongs to this View. Its Text/template leases stay
    // shared, but Leave must not mutate the caller's shell or another View.
    auto owned = std::make_shared<BacklogActualRowConsumer>(*consumer);
    if (!owned->recheck()) throw std::logic_error("actual backlog binding became stale during capability copy");
    actual_rows_ = std::move(owned);
}
void BacklogView::invalidate_actual_rows() noexcept {
    if (!actual_rows_) return;
    for (auto& page : pages_) {
        if (page.rendered.owner == actual_rows_->receiver && page.rendered.message == actual_rows_->message) {
            page.rendered = {}; page.materialized = false;
        }
    }
}
bool BacklogView::enter(const BacklogStore& store, BacklogViewOptions options) {
    BuildGuard guard(building_);
    validate_options(options);
    if (store.size() == 0) return false;
    if (session_ == std::numeric_limits<std::uint64_t>::max())
        throw std::length_error("backlog session identity exhausted");
    auto sources = store.snapshot_pages();
    if (actual_rows_) {
        if (options.mode != BacklogViewMode::pages || !actual_rows_->receiver || !actual_rows_->recheck())
            throw std::logic_error("actual backlog Enter requires its page-mode supplied display receiver");
        std::vector<Page> next; next.reserve(sources.size());
        for (std::size_t index = 0; index < sources.size(); ++index) {
            Page page; page.source = std::move(sources[index]);
            if (page.source.logical_bounds) page.height = static_cast<float>(page.source.logical_bounds->height);
            else {
                // Metadata-free history retains a true private Ready row. A
                // logical height, including an actual zero, is not a rectangle.
                page.rendered = builder_(page.source, {index, options.mode, options.viewport});
                validate_private_history_row(page.rendered, *actual_rows_);
                page.height = static_cast<float>(page.rendered.logical_height); page.materialized = true;
            }
            next.push_back(std::move(page));
        }
        if (next.size() > limits_.max_pages) throw std::length_error("actual backlog view page count exceeded");
        const auto placement = place_pages(next, options);
        for (std::size_t i=0;i<next.size();++i) next[i].offset=placement.offsets[i];
        const auto consumer=actual_rows_;
        auto input=consumer->prepare_page(next.back().source);
        if (input.page.native_fonts != next.back().source.native_fonts)
            throw std::logic_error("actual page preparation changed its captured native font authority");
        next.back().rendered = {}; next.back().materialized = false;
        publish_top(0); pages_.swap(next); options_=options; selected_=pages_.size()-1;
        scroll_minimum_=placement.minimum; ++session_; active_=true;
        auto row=produce_backlog_actual_row_into(*consumer->text_template,consumer->receiver,consumer->message,
            BacklogActualRowOperation::enter,input,{selected_,options.mode,options.viewport},consumer->recheck);
        auto published=pages_; published[selected_].rendered=std::move(row); published[selected_].materialized=true;
        validate_pages(published,options_); pages_.swap(published); return true;
    }
    if (sources.size() > limits_.max_pages) throw std::length_error("backlog view page count exceeded");
    std::vector<Page> next;
    next.reserve(sources.size());
    for (std::size_t index = 0; index < sources.size(); ++index) {
        Page page; page.source = std::move(sources[index]);
        if (page.source.logical_bounds) page.height = static_cast<float>(page.source.logical_bounds->height);
        else {
            page.rendered = builder_(page.source, {index, options.mode, options.viewport});
            page.height = static_cast<float>(page.rendered.logical_height); page.materialized = true;
        }
        if (!std::isfinite(page.height) || page.height < 0 || page.height > 1e6)
            throw std::invalid_argument("backlog page requires bounded actual logical height");
        next.push_back(std::move(page));
    }
    auto placement = place_pages(next, options);
    for (std::size_t i = 0; i < next.size(); ++i) next[i].offset = placement.offsets[i];
    const auto selected = next.size() - 1;
    const auto top = options.mode == BacklogViewMode::scroll ? placement.minimum : 0;
    prepare_visible_pages(next, options, selected, top);
    validate_pages(next, options);
    publish_top(top);
    pages_.swap(next); options_ = options; selected_ = selected;
    scroll_minimum_ = placement.minimum; ++session_; active_ = true;
    return true;
}
void BacklogView::validate_pages(const std::vector<Page>& pages, const BacklogViewOptions& options) const {
    std::size_t commands = 0, voices = 0, retained_bytes = 0, logical_objects = 0;
    std::set<const RgbaImage*> retained;
    for (const auto& page : pages) {
        if (!page.materialized) continue;
        const auto& rendered = page.rendered;
        if (!std::isfinite(rendered.logical_height) || rendered.logical_height < 0
            || rendered.logical_height > 1e6)
            throw std::invalid_argument("backlog builder needs a bounded actual logical height");
        if (rendered.commands.size() > limits_.max_commands - commands
            || rendered.voices.size() > limits_.max_voice_regions - voices)
            throw std::length_error("backlog rendered page budget exceeded");
        commands += rendered.commands.size();
        voices += rendered.voices.size();
        DrawList check;
        check.width = static_cast<unsigned>(options.viewport.width);
        check.height = static_cast<unsigned>(options.viewport.height);
        check.commands = rendered.commands;
        RenderLimits check_limits;
        check_limits.max_dimension = 8192;
        check_limits.max_commands = limits_.max_commands;
        validate_draw_list(check, check_limits);
        if (rendered.logical_envelope) {
            const auto count = rendered.logical_envelope->objects.capacity();
            if (count > limits_.max_logical_objects - logical_objects)
                throw std::length_error("backlog retained Ready geometry budget exceeded");
            logical_objects += count;
            Scene geometry_check;
            SceneNode node; node.logical_envelope = rendered.logical_envelope;
            geometry_check.create(1, std::move(node));
        }
        for (const auto& command : rendered.commands) {
            if (!command.image || !retained.insert(command.image.get()).second) continue;
            if (command.image->pixels.size() > limits_.max_retained_image_bytes - retained_bytes)
                throw std::length_error("backlog retained glyph image budget exceeded");
            retained_bytes += command.image->pixels.size();
        }
        for (const auto& span : rendered.voice_spans) {
            validate_tag(span.voice);
            if (span.first > span.last || span.voice.name != "voice"
                || std::none_of(page.source.tags.begin(), page.source.tags.end(),
                    [&](const auto& tag) { return same_tag(tag, span.voice); }))
                throw std::invalid_argument("backlog row has an uncaptured/invalid voice span");
        }
        for (const auto& voice : rendered.voices) {
            validate_voice(voice);
            if (std::none_of(page.source.tags.begin(), page.source.tags.end(),
                [&](const auto& tag) { return same_tag(tag, voice.voice); }))
                throw std::invalid_argument("backlog builder returned an uncaptured voice block");
        }
        if (rendered.polygons.capacity() > limits_.max_logical_objects - logical_objects)
            throw std::length_error("backlog retained polygon budget exceeded");
        logical_objects += rendered.polygons.capacity();
        for (const auto& polygon : rendered.polygons) validate_text_polygon(polygon);
    }
}
void BacklogView::prepare_visible_pages(std::vector<Page>& pages, const BacklogViewOptions& options,
    std::size_t selected, float top) const {
    if (actual_rows_) {
        if (options.mode != BacklogViewMode::pages || !actual_rows_->receiver || !actual_rows_->recheck()
            || selected >= pages.size() || !pages[selected].materialized)
            throw std::logic_error("actual backlog frame requires its completed selected row prefix");
        auto& page=pages[selected];
        if (page.rendered.owner != actual_rows_->receiver || page.rendered.message != actual_rows_->message
            || page.rendered.owner->actual_timeline().owner_page_generation(page.rendered.message)
                != std::optional<std::uint64_t>(page.rendered.page_generation))
            throw std::logic_error("actual backlog frame row was replaced outside its producer");
        page.rendered=project_backlog_text_page(page.rendered.owner,page.rendered.message,
            {selected,options.mode,options.viewport},page.rendered.logical_height,page.rendered.voice_spans);
        return;
    }
    for (std::size_t index = 0; index < pages.size(); ++index) {
        auto& page = pages[index];
        const auto upper = page.offset + top + (page.source.logical_bounds ? static_cast<float>(page.source.logical_bounds->y) : 0);
        const bool visible = options.mode == BacklogViewMode::pages ? index == selected
            : upper <= options.viewport.height && upper + page.height >= 0;
        if (visible && !page.materialized) {
            page.rendered = builder_(page.source, {index, options.mode, options.viewport}); page.materialized = true;
        } else if (!visible && page.source.logical_bounds && page.materialized) {
            page.rendered = {}; page.materialized = false;
        }
        if (visible && page.materialized && page.rendered.owner) {
            if (page.rendered.owner->actual_timeline().owner_page_generation(page.rendered.message)
                != std::optional<std::uint64_t>(page.rendered.page_generation))
                throw std::logic_error("backlog row was replaced without its actual producer publication");
            // The existing manager owns work/time. This frame consumer merely
            // rebuilds draw/hit caches from its then-live actual row receiver.
            page.rendered = project_backlog_text_page(page.rendered.owner, page.rendered.message,
                {index, options.mode, options.viewport}, page.rendered.logical_height, page.rendered.voice_spans);
        }
    }
}
std::size_t BacklogView::materialized_pages() const noexcept {
    return static_cast<std::size_t>(std::count_if(pages_.begin(), pages_.end(), [](const auto& page) { return page.materialized; }));
}
void BacklogView::prepare_visible() {
    BuildGuard guard(building_); if (!active_) return;
    auto next = pages_; prepare_visible_pages(next, options_, selected_, current_top()); validate_pages(next, options_);
    pages_.swap(next);
}
float BacklogView::current_top() const noexcept {
    return position_.valid() ? static_cast<float>(position_.transform().position.y) : top_;
}
float BacklogView::top() const { return current_top(); }
void BacklogView::bind_position(LayerPropertyView owner, std::shared_ptr<LayerPropertyOwners> properties) {
    if (building_) throw std::logic_error("backlog position binding from builder is unsupported");
    if (!properties || !properties->owns(owner)) throw std::invalid_argument("backlog needs its actual position property authority");
    const auto value = owner.transform().position.y;
    if (!std::isfinite(value) || std::abs(value) > 1e6) throw std::invalid_argument("backlog inherited position must be bounded");
    auto next = pages_; BuildGuard guard(building_);
    prepare_visible_pages(next, options_, selected_, static_cast<float>(value)); validate_pages(next, options_);
    position_ = std::move(owner); properties_ = std::move(properties); pages_.swap(next);
}
void BacklogView::publish_top(float top) {
    if (!position_.valid()) { top_ = top; return; }
    constexpr auto maximum = LayerPropertyOwners::maximum_owners;
    if (retired_positions_.size() >= maximum)
        throw std::length_error("backlog inherited position retirement needs its safe point");
    // Reserve a separate wrapper candidate. No live capacity changes before
    // all count/actual-capacity/growth-peak and property checks have succeeded.
    std::vector<LayerPropertyEdit> expanded;
    if (retired_positions_.size() == retired_positions_.capacity()) {
        const auto desired = std::min(maximum, std::max(std::size_t{1},
            retired_positions_.capacity() * 2));
        if (desired > limits_.max_position_edit_metadata_bytes / sizeof(LayerPropertyEdit))
            throw std::length_error("backlog position wrapper preflight budget exceeded");
        expanded.reserve(desired);
        if (expanded.capacity() > maximum
            || expanded.capacity() > limits_.max_position_edit_metadata_bytes / sizeof(LayerPropertyEdit))
            throw std::length_error("backlog position actual wrapper capacity exceeded");
        const auto live_bytes = retired_positions_.capacity() * sizeof(LayerPropertyEdit);
        const auto new_bytes = expanded.capacity() * sizeof(LayerPropertyEdit);
        if (live_bytes > limits_.max_position_edit_metadata_bytes - new_bytes)
            throw std::length_error("backlog position old/new wrapper peak exceeded");
    } else if (position_edit_metadata_bytes() > limits_.max_position_edit_metadata_bytes) {
        throw std::length_error("backlog position retained wrapper budget exceeded");
    }
    auto value = position_.snapshot(); value.transform.position.y = top;
    value.node.properties.transform = compose_layer_transform(value.transform);
    auto edit = properties_->prepare({{position_, std::move(value)}});
    if (!properties_->can_commit(edit))
        throw std::logic_error("backlog inherited position became stale before publication");
    // Moving tokens is noexcept, and every push fits already checked capacity.
    // The replaced property leases stay owned until the embedding safe point.
    if (expanded.capacity()) {
        for (auto& old : retired_positions_) expanded.push_back(std::move(old));
        retired_positions_.swap(expanded);
    }
    retired_positions_.push_back(std::move(edit));
    if (!properties_->commit(std::move(retired_positions_.back()))) std::terminate();
}
std::size_t BacklogView::position_edit_metadata_bytes() const noexcept {
    return retired_positions_.capacity() * sizeof(LayerPropertyEdit);
}
void BacklogView::retire_position_edits() noexcept { retired_positions_.clear(); }
std::size_t BacklogView::retained_metadata_bytes() const {
    std::size_t bytes=sizeof(BacklogView);
    const auto charge=[&](std::size_t amount) {
        if (amount>std::numeric_limits<std::size_t>::max()-bytes)
            throw std::overflow_error("backlog retained metadata size overflow");
        bytes+=amount;
    };
    const auto array=[&](std::size_t count,std::size_t width) {
        if (width && count>std::numeric_limits<std::size_t>::max()/width)
            throw std::overflow_error("backlog retained metadata capacity overflow");
        charge(count*width);
    };
    const auto tag_bytes=[&](const ScriptTag& tag) {
        charge(tag.name.capacity()); charge(tag.source.capacity());
        // Existing project ordered-map node charge; the map object itself is
        // already contained in its ScriptTag wrapper.
        array(tag.parameters.size(),sizeof(decltype(tag.parameters)::value_type));
        array(tag.parameters.size(),3*sizeof(void*));
        for (const auto& field : tag.parameters) {
            charge(field.first.capacity()); charge(field.second.capacity());
        }
    };
    const auto fonts_bytes=[&](const FontStack& fonts) {
        array(fonts.capacity(),sizeof(FontStyle));
        for (const auto& font : fonts) {
            charge(font.face.capacity()); charge(font.ruby_face.capacity());
            if (font.layout.align) charge(font.layout.align->capacity());
        }
    };
    array(pages_.capacity(),sizeof(Page));
    array(retired_positions_.capacity(),sizeof(LayerPropertyEdit));
    if (actual_rows_) charge(sizeof(BacklogActualRowConsumer));
    for (std::size_t index=0;index<pages_.size();++index) {
        const auto& page=pages_[index];
        charge(page.source.annotation.capacity());
        array(page.source.tags.capacity(),sizeof(ScriptTag));
        for (const auto& tag : page.source.tags) tag_bytes(tag);
        fonts_bytes(page.source.start_fonts);
        if (page.source.native_fonts) fonts_bytes(*page.source.native_fonts);
        const auto& row=page.rendered;
        array(row.commands.capacity(),sizeof(DrawQuad));
        array(row.voices.capacity(),sizeof(BacklogVoiceRegion));
        for (const auto& voice : row.voices) tag_bytes(voice.voice);
        array(row.voice_spans.capacity(),sizeof(BacklogVoiceSpan));
        for (const auto& span : row.voice_spans) tag_bytes(span.voice);
        array(row.polygons.capacity(),sizeof(TextPolygon));
        if (row.logical_envelope) {
            bool previous=false;
            for (std::size_t before=0;before<index;++before)
                if (pages_[before].rendered.logical_envelope.get()==row.logical_envelope.get()) {
                    previous=true; break;
                }
            if (!previous) {
                charge(sizeof(SceneLogicalEnvelope));
                array(row.logical_envelope->objects.capacity(),sizeof(SceneLogicalEnvelopeObject));
            }
        }
    }
    // Inline shared_ptr/std::function wrappers are above. Shared Text/property/
    // template/image/service graphs and opaque callback targets belong to the
    // common embedding ledgers; this read neither copies nor invokes them.
    return bytes;
}
bool BacklogView::refresh(const BacklogStore& store) {
    BuildGuard guard(building_);
    // An actual page View owns the sources captured at Enter. Nested script
    // callers may append mutable history without replacing that entry graph.
    if (active_ && actual_rows_) return false;
    const auto sources = store.snapshot_pages();
    if (sources.size() == pages_.size()) {
        bool equal = true;
        for (std::size_t index = 0; index < sources.size(); ++index)
            equal = equal && same_page(sources[index], pages_[index].source);
        if (equal) return false;
    }
    if (session_ == std::numeric_limits<std::uint64_t>::max())
        throw std::length_error("backlog session identity exhausted");
    BacklogView candidate(builder_, limits_, actual_template_);
    if (!candidate.enter(store, options_)) {
        publish_top(0);
        std::vector<Page>{}.swap(pages_);
        active_ = false; selected_ = 0; top_ = scroll_minimum_ = 0; ++session_;
        return true;
    }
    auto selected = std::min(selected_, candidate.pages_.size() - 1);
    if (selected_ < pages_.size()) {
        for (std::size_t index = 0; index < candidate.pages_.size(); ++index)
            if (same_page(pages_[selected_].source, candidate.pages_[index].source)) {
                selected = index; break;
            }
    }
    const auto top = options_.mode == BacklogViewMode::scroll
        ? std::clamp(current_top(), candidate.scroll_minimum_, 0.0f) : 0;
    prepare_visible_pages(candidate.pages_, options_, selected, top); validate_pages(candidate.pages_, options_);
    publish_top(top); pages_.swap(candidate.pages_);
    selected_ = selected;
    scroll_minimum_ = candidate.scroll_minimum_;
    active_ = true; ++session_;
    return true;
}
void BacklogView::leave() {
    if (building_) throw std::logic_error("backlog mutation from builder is unsupported");
    if (active_ && actual_rows_ && actual_rows_->receiver) {
        clear_backlog_actual_leave(*actual_rows_->text_template,actual_rows_->receiver,actual_rows_->message,
            actual_rows_->recheck);
        invalidate_actual_rows();
        actual_rows_->receiver.reset(); // Only BackLog's display lease.
        std::vector<Page>{}.swap(pages_); active_=false; selected_=0; top_=scroll_minimum_=0;
        // Clear/drop/selection is the completed Leave prefix. A fallible bound
        // Top publication must not leave a fictitious active, receiverless row.
        publish_top(0); return;
    }
    publish_top(0); std::vector<Page>{}.swap(pages_);
    active_ = false;
    selected_ = 0;
    top_ = scroll_minimum_ = 0;
}
bool BacklogView::execute(bool older, bool newer) {
    BuildGuard guard(building_);
    if (!active_) return false;
    if (actual_rows_) {
        if (options_.mode != BacklogViewMode::pages || !actual_rows_->receiver || !actual_rows_->recheck())
            throw std::logic_error("actual backlog navigation lacks its current display receiver");
        auto target=selected_; auto operation=BacklogActualRowOperation::older;
        if (older) { if (target) --target; }
        else if (newer) { if (target+1==pages_.size()) return true; ++target; operation=BacklogActualRowOperation::newer; }
        if (target==selected_) { auto next=pages_; prepare_visible_pages(next,options_,selected_,current_top()); validate_pages(next,options_); pages_.swap(next); return false; }
        const auto consumer=actual_rows_;
        const auto previous = selected_;
        std::optional<BacklogRenderedPage> retained;
        if (!pages_[previous].source.logical_bounds) {
            retained = builder_(pages_[previous].source, {previous, options_.mode, options_.viewport});
            validate_private_history_row(*retained, *consumer);
            if (static_cast<float>(retained->logical_height) != pages_[previous].height)
                throw std::logic_error("rebuilt actual history row changed its entry logical height");
        }
        auto input=consumer->prepare_page(pages_[target].source);
        if (input.page.native_fonts != pages_[target].source.native_fonts)
            throw std::logic_error("actual page preparation changed its captured native font authority");
        auto row=produce_backlog_actual_row_into(*consumer->text_template,consumer->receiver,consumer->message,
            operation,input,{target,options_.mode,options_.viewport},consumer->recheck,
            [this,target,previous,&retained]() noexcept {
                invalidate_actual_rows();
                if (retained) {
                    pages_[previous].rendered = std::move(*retained); pages_[previous].materialized = true;
                }
                pages_[target].rendered = {}; pages_[target].materialized = false;
                selected_=target;
            });
        auto published=pages_; published[selected_].rendered=std::move(row); published[selected_].materialized=true;
        validate_pages(published,options_); pages_.swap(published); return false;
    }
    auto next = pages_; auto selected = selected_;
    if (options_.mode == BacklogViewMode::scroll) {
        prepare_visible_pages(next, options_, selected, current_top()); validate_pages(next, options_); pages_.swap(next);
        return false;
    }
    if (older) {
        if (selected) --selected;
    } else if (newer) {
        if (selected + 1 == pages_.size()) return true;
        ++selected;
    }
    prepare_visible_pages(next, options_, selected, current_top()); validate_pages(next, options_);
    pages_.swap(next); selected_ = selected;
    return false;
}
void BacklogView::set_top(float top) {
    if (building_) throw std::logic_error("backlog mutation from builder is unsupported");
    if (!std::isfinite(top) || std::abs(top) > 1e6) throw std::invalid_argument("backlog top must be bounded finite");
    if (!active_ || options_.mode != BacklogViewMode::scroll || scroll_minimum_ == 0) return;
    BuildGuard guard(building_);
    const auto old = current_top();
    const auto bounded = top < old ? std::max(top, scroll_minimum_) : std::min(top, 0.0f);
    if (bounded == old) return;
    auto next = pages_; prepare_visible_pages(next, options_, selected_, bounded); validate_pages(next, options_);
    publish_top(bounded); pages_.swap(next);
}
void BacklogView::scroll_by(float delta) {
    if (!std::isfinite(delta)) throw std::invalid_argument("backlog scroll delta must be finite");
    const auto requested = current_top() + delta;
    if (!std::isfinite(requested)) throw std::invalid_argument("backlog scroll delta overflow");
    set_top(requested);
}
void BacklogView::set_margins(float top, float middle, float bottom) {
    if (building_) throw std::logic_error("backlog mutation from builder is unsupported");
    auto options = options_;
    options.margin_top = top; options.margin_middle = middle; options.margin_bottom = bottom;
    validate_options(options);
    BuildGuard guard(building_); auto next = pages_;
    auto placement = place_pages(next, options);
    for (std::size_t i = 0; i < next.size(); ++i) next[i].offset = placement.offsets[i];
    const auto bounded = std::clamp(current_top(), placement.minimum, 0.0f);
    prepare_visible_pages(next, options, selected_, bounded); validate_pages(next, options);
    publish_top(bounded); pages_.swap(next);
    options_ = options;
    scroll_minimum_ = placement.minimum;
}
float BacklogView::translation(std::size_t index) const noexcept {
    return static_cast<float>(options_.viewport.y)
        + (options_.mode == BacklogViewMode::scroll ? pages_[index].offset + current_top() : 0);
}
std::pair<std::int32_t, std::int32_t> BacklogView::display_pages() const noexcept {
    if (!active_ || pages_.empty()) return {-1, -1};
    if (options_.mode == BacklogViewMode::pages)
        return {static_cast<std::int32_t>(selected_), static_cast<std::int32_t>(selected_)};
    std::int32_t first = -1, last = -1;
    for (std::size_t index = 0; index < pages_.size(); ++index) {
        const auto upper = pages_[index].offset + current_top()
            + (pages_[index].source.logical_bounds ? static_cast<float>(pages_[index].source.logical_bounds->y) : 0);
        if (upper > options_.viewport.height
            || upper + pages_[index].height < 0) continue;
        if (first < 0) first = static_cast<std::int32_t>(index);
        last = static_cast<std::int32_t>(index);
    }
    return {first, last};
}
std::optional<float> BacklogView::page_offset(std::size_t index) const noexcept {
    if (index >= pages_.size()) return std::nullopt;
    return pages_[index].offset;
}
std::optional<std::string> BacklogView::annotation(std::size_t index) const {
    if (index >= pages_.size()) return std::nullopt;
    return pages_[index].source.annotation;
}
std::vector<DrawQuad> BacklogView::draw_quads() const {
    std::vector<DrawQuad> result;
    const auto range = display_pages();
    if (range.first < 0) return result;
    for (auto index = range.first; index <= range.second; ++index) {
        if (!pages_[static_cast<std::size_t>(index)].materialized)
            throw std::logic_error("visible backlog page needs its ordinary frame preparation");
        const Affine2D placement{1, 0, 0, 1, double(options_.viewport.x), translation(index)};
        for (auto command : pages_[static_cast<std::size_t>(index)].rendered.commands) {
            command.transform = compose_affine(placement, command.transform);
            if (command.clip) {
                const auto left = std::max(double(options_.viewport.x), double(command.clip->x) + placement.tx);
                const auto upper = std::max(double(options_.viewport.y), double(command.clip->y) + placement.ty);
                const auto right = std::min(double(options_.viewport.x) + options_.viewport.width,
                    double(command.clip->x) + placement.tx + command.clip->width);
                const auto lower = std::min(double(options_.viewport.y) + options_.viewport.height,
                    double(command.clip->y) + placement.ty + command.clip->height);
                if (right <= left || lower <= upper) command.clip = PixelRect{0, 0, 0, 0};
                else command.clip = PixelRect{static_cast<int>(std::floor(left)), static_cast<int>(std::floor(upper)),
                    static_cast<int>(std::ceil(right) - std::floor(left)),
                    static_cast<int>(std::ceil(lower) - std::floor(upper))};
            } else command.clip = options_.viewport;
            result.push_back(std::move(command));
        }
    }
    return result;
}
DrawList BacklogView::draw_list(unsigned width, unsigned height) const {
    DrawList result;
    result.width = width; result.height = height;
    result.commands = draw_quads();
    validate_draw_list(result);
    return result;
}
std::optional<BacklogVoiceRequest> BacklogView::pick_voice(const InputSnapshot& input,
    Affine2D stage_transform) const {
    validate_input(input);
    if (!active_ || !query_key(input, 1, KeyQuery::decide)) return std::nullopt;
    const auto inverse = inverse_layer_hit_transform(stage_transform);
    if (!inverse) throw std::invalid_argument("backlog link requires invertible stage transform");
    const float x = static_cast<float>(input.raw_mouse.x) + 0.5f;
    const float y = static_cast<float>(input.raw_mouse.y) + 0.5f;
    const Point local{static_cast<float>(inverse->a) * x + static_cast<float>(inverse->c) * y
                        + static_cast<float>(inverse->tx),
                      static_cast<float>(inverse->b) * x + static_cast<float>(inverse->d) * y
                        + static_cast<float>(inverse->ty)};
    const FloatRect viewport{double(options_.viewport.x), double(options_.viewport.y),
        double(options_.viewport.width), double(options_.viewport.height)};
    if (!rectangle_contains(viewport, local)) return std::nullopt;
    const auto range = display_pages();
    if (range.first < 0) return std::nullopt;
    for (auto index = range.second; index >= range.first; --index) {
        const auto& page = pages_[static_cast<std::size_t>(index)];
        const auto links=page.rendered.owner ? page.rendered.owner->owner_link_characters(page.rendered.message)
            : std::vector<TextLinkCharacters>{};
        const Point in_page{local.x - options_.viewport.x, local.y - translation(index)};
        for (auto voice = page.rendered.voices.rbegin(); voice != page.rendered.voices.rend(); ++voice) {
            if (page.rendered.owner && std::none_of(links.begin(),links.end(),[&](const auto& link){
                return link.id==voice->link && link.enabled;
            })) continue;
            bool hit = rectangle_contains(voice->bounds, in_page);
            if (hit && voice->hit_inverse) {
                const auto& inverse = *voice->hit_inverse;
                const auto local_hit = Point{inverse.a * in_page.x + inverse.c * in_page.y + inverse.tx,
                                            inverse.b * in_page.x + inverse.d * in_page.y + inverse.ty};
                hit = rectangle_contains(voice->hit_bounds, local_hit);
                if (voice->hit_clip) { const auto& clip = *voice->hit_clip;
                    hit = hit && rectangle_contains({double(clip.x),double(clip.y),double(clip.width),double(clip.height)}, in_page);
                }
            }
            if (hit)
                return BacklogVoiceRequest{session_, static_cast<std::size_t>(index), voice->voice,
                    page.rendered.owner, page.rendered.message, page.rendered.page_generation, voice->link};
        }
    }
    return std::nullopt;
}
std::vector<SceneLogicalEnvelopeObject> BacklogView::logical_objects() const {
    std::vector<SceneLogicalEnvelopeObject> result;
    const auto range = display_pages();
    if (range.first < 0) return result;
    for (auto index = range.first; index <= range.second; ++index) {
        const auto& page = pages_[static_cast<std::size_t>(index)];
        if (!page.rendered.logical_envelope)
            throw std::logic_error("backlog builder supplied no actual Ready logical geometry");
        const auto base = result.size();
        const Affine2D placement{1,0,0,1,double(options_.viewport.x),translation(index)};
        for (auto object : page.rendered.logical_envelope->objects) {
            if (result.size() >= 65536 || base > UINT32_MAX)
                throw std::length_error("backlog logical object budget exceeded");
            if (object.parent == UINT32_MAX) object.transform = compose_affine(placement, object.transform);
            else object.parent += static_cast<std::uint32_t>(base);
            result.push_back(std::move(object));
        }
    }
    return result;
}
bool BacklogView::accepts(const BacklogVoiceRequest& request) const noexcept {
    if (!active_ || request.session != session_ || request.page >= pages_.size()) return false;
    const auto range = display_pages();
    if (range.first < 0 || request.page < static_cast<std::size_t>(range.first)
        || request.page > static_cast<std::size_t>(range.second)) return false;
    const auto& page = pages_[request.page];
    if (!page.materialized || request.owner != page.rendered.owner || request.message != page.rendered.message
        || request.page_generation != page.rendered.page_generation
        || (request.owner && (!request.owner->owner_ready_for_draw(request.message)
            || request.owner->actual_timeline().owner_page_generation(request.message)
                != std::optional<std::uint64_t>(request.page_generation))))
        return false;
    for (const auto& region : page.rendered.voices)
        if (same_tag(region.voice, request.voice)
            && (!page.rendered.owner || (request.link && region.link==request.link))) return true;
    return false;
}
} // namespace selenis
