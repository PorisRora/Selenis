// SPDX-License-Identifier: GPL-3.0-or-later
#include "decimal_chars.hpp"
#include "selenis/command_policy.hpp"
#include "selenis/ui_slider.hpp"
#include "selenis/layer_hit.hpp"
#include "selenis/layer_tree.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
const std::string& required(const ScriptTag& tag, const char* field) {
    const auto found = tag.parameters.find(field);
    if (found == tag.parameters.end())
        throw std::invalid_argument(std::string("slider requires ") + field);
    return found->second;
}
float coordinate(const ScriptTag& tag, const char* field) {
    const auto found = tag.parameters.find(field);
    if (found == tag.parameters.end() || found->second.empty()) return 0;
    if (command_log_and_return) return static_cast<float>(command_atof(found->second));
    std::string_view text = found->second;
    if (text.front() == '+') text.remove_prefix(1);
    float value = 0;
    const auto parsed = parse_decimal_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()
        || !std::isfinite(value) || std::abs(value) > 1e6)
        throw std::invalid_argument("slider coordinate requires bounded finite decimal");
    return value;
}
std::int32_t integer(const std::string& source) {
    if (command_log_and_return) return command_atoi(source);
    if (source.empty()) return 0;
    std::string_view text = source;
    if (text.front() == '+') text.remove_prefix(1);
    std::int32_t value = 0;
    const auto parsed = parse_decimal_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size())
        throw std::invalid_argument("slider number requires signed int32 decimal");
    return value;
}
void validate_image(const std::shared_ptr<const RgbaImage>& image) {
    if (!image) throw std::invalid_argument("slider requires two present images");
    if (!image->width || !image->height || image->width > 8192 || image->height > 8192
        || std::uint64_t(image->width) * image->height * 4 > 64 * 1024 * 1024
        || image->pixels.size() != std::uint64_t(image->width) * image->height * 4)
        throw std::invalid_argument("slider image is malformed or exceeds project budget");
}
}

SliderParameters parse_slider_parameters(const ScriptTag& tag) {
    validate_tag(tag);
    if (tag.name != "slider") throw std::invalid_argument("slider preparation requires slider");
    for (const auto& field : tag.parameters) {
        if (event_routing_field(tag, field.first)) continue;
        if (field.first != "id" && field.first != "x" && field.first != "y"
            && field.first != "width" && field.first != "height"
            && field.first != "background_path" && field.first != "controller_path"
            && field.first != "var_min" && field.first != "var_max" && field.first != "var_name")
            { if (!command_log_and_return) throw std::invalid_argument("unsupported slider field"); }
    }
    const auto width = tag.parameters.find("width"), height = tag.parameters.find("height");
    if (width == tag.parameters.end() && height == tag.parameters.end())
        throw std::invalid_argument("slider requires width or height axis selector");
    if (width != tag.parameters.end()) (void)integer(width->second);
    if (height != tag.parameters.end()) (void)integer(height->second);
    SliderParameters result;
    result.id = LayerPath::parse(required(tag, "id")).name();
    result.origin = {coordinate(tag, "x"), coordinate(tag, "y")};
    result.axis = width != tag.parameters.end() ? SliderAxis::horizontal : SliderAxis::vertical;
    result.background_path = required(tag, "background_path");
    result.controller_path = required(tag, "controller_path");
    result.variable = required(tag, "var_name");
    if (result.variable.empty() || result.variable.size() > 1024
        || result.variable.find('\0') != result.variable.npos)
        throw std::invalid_argument("slider variable requires a nonempty bounded name");
    result.minimum = integer(required(tag, "var_min"));
    result.maximum = integer(required(tag, "var_max"));
    return result;
}

struct UiSlider::ControllerStage {
    LayerPropertyEdit edit;
    LayerPropertyView controller;
    std::shared_ptr<LayerPropertyOwners> properties;
    bool cancelled = false;
};
UiSlider::UiSlider(std::shared_ptr<LayerPropertyOwners> properties)
    : properties_(std::move(properties)) {
    if (!properties_) throw std::invalid_argument("default slider requires an actual property factory");
    LayerPropertyValue empty;
    empty.surface.availability = LayerSurfaceAvailability::absent;
    empty.cache.availability = LayerSurfaceAvailability::absent;
    background_owner_ = properties_->create(empty);
    controller_owner_ = properties_->create(std::move(empty));
}
UiSlider::UiSlider(SliderParameters parameters, std::shared_ptr<const RgbaImage> background,
    std::shared_ptr<const RgbaImage> controller, std::int32_t initial_value,
    std::shared_ptr<LayerPropertyOwners> properties)
    : UiSlider(properties ? std::move(properties) : std::make_shared<LayerPropertyOwners>(1)) {
    parameters_ = std::move(parameters); background_ = std::move(background);
    controller_ = std::move(controller);
    controller_origin_ = parameters_.origin;
    validate_image(background_);
    validate_image(controller_);
    if (!std::isfinite(parameters_.origin.x) || !std::isfinite(parameters_.origin.y)
        || std::abs(parameters_.origin.x) > 1e6 || std::abs(parameters_.origin.y) > 1e6)
        throw std::invalid_argument("slider origin exceeds coordinate bounds");
    parameters_.origin = {static_cast<float>(parameters_.origin.x), static_cast<float>(parameters_.origin.y)};
    controller_origin_ = parameters_.origin;
    const auto span = std::int64_t(parameters_.maximum) - parameters_.minimum;
    if (span <= 0 || span > std::numeric_limits<std::int32_t>::max())
        throw std::invalid_argument("slider requires a positive int32 value span");
    if (parameters_.axis != SliderAxis::horizontal && parameters_.axis != SliderAxis::vertical)
        throw std::invalid_argument("invalid slider axis");
    const bool horizontal = parameters_.axis == SliderAxis::horizontal;
    const auto background_extent = horizontal ? background_->width : background_->height;
    const auto controller_extent = horizontal ? controller_->width : controller_->height;
    if (background_extent <= controller_extent)
        throw std::invalid_argument("slider requires positive controller travel");
    travel_ = static_cast<float>(background_extent - controller_extent);
    span_ = static_cast<float>(span);
    const auto initial_delta = std::int64_t(initial_value) - parameters_.minimum;
    if (initial_delta < std::numeric_limits<std::int32_t>::min()
        || initial_delta > std::numeric_limits<std::int32_t>::max())
        throw std::invalid_argument("slider initial delta exceeds ordinary signed-int32 domain");
    const float offset = (travel_ * static_cast<float>(initial_delta)) / span_;
    if (!std::isfinite(offset) || std::abs(offset) > 1e6)
        throw std::invalid_argument("slider initial position exceeds coordinate bound");
    // The ordinary Init does not clamp a caller's initial variable value.
    if (horizontal) controller_origin_.x = static_cast<float>(parameters_.origin.x) + offset;
    else controller_origin_.y = static_cast<float>(parameters_.origin.y) + offset;
    auto background_value = background_owner_.snapshot(), controller_value = controller_owner_.snapshot();
    background_value.node.kind = SceneNodeKind::image;
    background_value.node.image = background_;
    background_value.node.bounds = {0, 0, double(background_->width), double(background_->height)};
    background_value.transform.position = parameters_.origin;
    background_value.node.properties.transform = compose_layer_transform(background_value.transform);
    background_value.surface = {LayerSurfaceAvailability::available, background_, {}};
    controller_value.node.kind = SceneNodeKind::image;
    controller_value.node.image = controller_;
    controller_value.node.bounds = {0, 0, double(controller_->width), double(controller_->height)};
    controller_value.transform.position = controller_origin_;
    controller_value.node.properties.transform = compose_layer_transform(controller_value.transform);
    controller_value.surface = {LayerSurfaceAvailability::available, controller_, {}};
    auto edit = properties_->prepare({{background_owner_, std::move(background_value)},
                                     {controller_owner_, std::move(controller_value)}});
    if (!properties_->commit(std::move(edit))) throw std::logic_error("slider initial property publication became stale");
    initialized_ = true;
}
UiSlider::~UiSlider() { callback_.reset(); }
UiSlider& UiSlider::operator=(const UiSlider& source) {
    if (source.pending_controller_ && !source.pending_controller_->edit.committed())
        throw std::logic_error("slider assignment cannot copy an unpublished input token");
    // Project pending work is not a native scalar/callable field. Replacing this
    // receiver cancels every lease of its old unpublished preparation token.
    if (pending_controller_) pending_controller_->cancelled = true;
    pending_controller_.reset();
    // Preserve the addressed native order; callback-copy failure can observe
    // already copied scalar/service/child fields. The final sample follows it.
    properties_ = source.properties_;
    parameters_ = source.parameters_;
    background_ = source.background_; controller_ = source.controller_;
    background_owner_ = source.background_owner_; controller_owner_ = source.controller_owner_;
    controller_origin_ = source.controller_origin_;
    travel_ = source.travel_; span_ = source.span_; dragging_ = source.dragging_;
    initialized_ = source.initialized_;
    callback_.assign_copy(source.callback_);
    last_drag_sample_ = source.last_drag_sample_;
    pending_controller_.reset();
    return *this;
}
UiSlider& UiSlider::operator=(UiSlider&& source) noexcept {
    if (this == &source) return *this;
    // Runtime moves the staging copy back to its live owner after publication.
    // That move can share the same token; cancelling it would invalidate the
    // incoming work. Only an unrelated receiver token is retired here.
    if (pending_controller_ && pending_controller_ != source.pending_controller_)
        pending_controller_->cancelled = true;
    pending_controller_.reset();
    callback_.reset();
    properties_ = std::move(source.properties_);
    background_owner_ = std::move(source.background_owner_);
    controller_owner_ = std::move(source.controller_owner_);
    parameters_ = std::move(source.parameters_);
    background_ = std::move(source.background_);
    controller_ = std::move(source.controller_);
    controller_origin_ = source.controller_origin_;
    travel_ = source.travel_; span_ = source.span_;
    last_drag_sample_ = source.last_drag_sample_;
    dragging_ = source.dragging_; initialized_ = source.initialized_;
    callback_ = std::move(source.callback_);
    pending_controller_ = std::move(source.pending_controller_);
    source.dragging_ = false; source.initialized_ = false;
    return *this;
}
UiSlider UiSlider::clone(bool copy) const {
    UiSlider result(properties_);
    if (copy) result = *this;
    return result;
}
Point UiSlider::controller_origin() const {
    const auto value = controller_owner_.snapshot();
    return value.transform.position;
}

std::optional<SliderChange> UiSlider::execute(const InputSnapshot& input,
    Affine2D stage_transform, bool enabled) {
    auto result = stage_execute(input, stage_transform, enabled);
    if (!commit_controller_change()) throw std::logic_error("slider controller property publication became stale");
    return result;
}
bool UiSlider::can_commit_controller_change() const noexcept {
    if (!pending_controller_) return true;
    const auto& pending = *pending_controller_;
    return !pending.cancelled && pending.controller.same_owner(controller_owner_)
        && pending.properties == properties_ && properties_->owns(pending.controller)
        && (pending.edit.committed() || properties_->can_commit(pending.edit));
}
bool UiSlider::commit_controller_change() noexcept {
    if (!can_commit_controller_change()) return false;
    return !pending_controller_ || pending_controller_->edit.committed()
        || properties_->commit(std::move(pending_controller_->edit));
}
std::optional<SliderChange> UiSlider::stage_execute(const InputSnapshot& input,
    Affine2D stage_transform, bool enabled) {
    if (pending_controller_ && !pending_controller_->edit.committed() && !pending_controller_->cancelled)
        throw std::logic_error("slider input token must be committed or discarded before another sample");
    pending_controller_.reset();
    validate_input(input);
    validate_affine(stage_transform);
    if (!initialized_) {
        cancel_drag();
        return std::nullopt; // Actual empty controls provide no drawable hit.
    }
    if (!enabled || !query_key(input, 1, KeyQuery::down)) {
        cancel_drag();
        return std::nullopt;
    }
    const auto inverse = inverse_layer_hit_transform(stage_transform);
    if (!inverse) throw std::invalid_argument("slider requires an invertible stage transform");
    const auto x = static_cast<float>(input.raw_mouse.x) + 0.5f;
    const auto y = static_cast<float>(input.raw_mouse.y) + 0.5f;
    Point local{static_cast<float>(inverse->a) * x + static_cast<float>(inverse->c) * y
                    + static_cast<float>(inverse->tx),
                static_cast<float>(inverse->b) * x + static_cast<float>(inverse->d) * y
                    + static_cast<float>(inverse->ty)};
    const bool horizontal = parameters_.axis == SliderAxis::horizontal;
    const auto background = background_owner_.snapshot();
    const auto controller = controller_owner_.snapshot();
    const auto background_bounds = background.node.logical_bounds();
    const auto controller_bounds = controller.node.logical_bounds();
    const auto live_origin = background.transform.position;
    if (horizontal) local.x -= static_cast<float>(controller_bounds.width) * 0.5f;
    else local.y -= static_cast<float>(controller_bounds.height) * 0.5f;
    const auto sample = static_cast<float>(horizontal ? local.x : local.y);
    if (!std::isfinite(sample) || !std::isfinite(local.x) || !std::isfinite(local.y))
        throw std::invalid_argument("slider inverse coordinates are not finite");
    if (!dragging_) {
        if (query_key(input, 1, KeyQuery::down_edge)
            && local.x >= live_origin.x && local.y >= live_origin.y
            && local.x <= live_origin.x + background_bounds.width - 1
            && local.y <= live_origin.y + background_bounds.height - 1)
            dragging_ = true;
        return std::nullopt;
    }
    if (sample == last_drag_sample_) return std::nullopt;
    const auto origin = static_cast<float>(horizontal ? live_origin.x : live_origin.y);
    // Native retains Init travel for the ordinary branch, but the outside
    // endpoint uses the then-live track edge and thumb extent.
    const auto background_extent = static_cast<float>(horizontal ? background_bounds.width : background_bounds.height);
    const auto controller_extent = static_cast<float>(horizontal ? controller_bounds.width : controller_bounds.height);
    const auto position = sample < origin ? origin : sample < origin + travel_ ? sample
        : origin + background_extent - controller_extent;
    const float scaled = ((position - origin) * span_) / travel_;
    if (!std::isfinite(scaled) || scaled < 0 || double(scaled) > std::numeric_limits<std::int32_t>::max())
        throw std::invalid_argument("slider callback value exceeds int32 range");
    // The checked callback omits +minimum. Preserve that observed relative value.
    SliderChange change{parameters_.variable, static_cast<std::int32_t>(scaled)};
    last_drag_sample_ = sample;
    controller_origin_ = controller.transform.position;
    if (horizontal) controller_origin_.x = position;
    else controller_origin_.y = position;
    auto value = controller_owner_.snapshot();
    value.transform.position = controller_origin_;
    value.node.properties.transform = compose_layer_transform(value.transform);
    auto edit = properties_->prepare({{controller_owner_, std::move(value)}});
    pending_controller_ = std::make_shared<ControllerStage>(ControllerStage{
        std::move(edit), controller_owner_, properties_, false});
    return change;
}

std::vector<DrawQuad> UiSlider::draw_quads() const {
    std::vector<DrawQuad> result;
    for (const auto& child : {background_owner_, controller_owner_}) {
        const auto value = child.snapshot();
        if (!value.node.image || !value.node.properties.visible) continue;
        DrawQuad command;
        command.image = value.node.image; command.bounds = value.node.bounds;
        command.transform = value.node.properties.transform;
        command.tint = value.node.properties.tint;
        command.tint.a *= value.node.properties.opacity;
        command.source = value.node.source; command.source_rectangle = value.node.source_rectangle;
        command.clip = value.node.properties.clip; command.sampling = value.node.sampling;
        command.shader = value.node.shader; command.ordinary_mask = value.node.ordinary_mask;
        command.style = value.node.style; command.surface_format = value.node.surface_format;
        result.push_back(std::move(command));
    }
    return result;
}

std::optional<UiSlider> prepare_slider(const ScriptTag& tag, const SliderImageReader& reader,
    std::int32_t initial_value, std::shared_ptr<LayerPropertyOwners> properties) {
    auto parameters = parse_slider_parameters(tag);
    if (!reader) throw std::invalid_argument("slider requires an image reader");
    auto background = reader(parameters.background_path);
    if (!background) return std::nullopt;
    auto controller = reader(parameters.controller_path);
    if (!controller) return std::nullopt;
    return UiSlider(std::move(parameters), std::move(background), std::move(controller), initial_value,
                    std::move(properties));
}
} // namespace selenis
