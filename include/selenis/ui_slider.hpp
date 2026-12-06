// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include "contracts.hpp"
#include "render_types.hpp"
#include "layer_property_owner.hpp"
#include "owned_callback.hpp"
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {
enum class SliderAxis { horizontal, vertical };
struct SliderParameters {
    std::string id, background_path, controller_path, variable;
    Point origin;
    SliderAxis axis = SliderAxis::horizontal;
    std::int32_t minimum = 0, maximum = 0;
};
struct SliderChange {
    std::string variable;
    std::int32_t value = 0;
};
using SliderImageReader = std::function<std::shared_ptr<const RgbaImage>(std::string_view)>;

// The width/height field's presence selects the axis. In the observed ordinary
// Init path, its numeric value does not resize the background image.
SliderParameters parse_slider_parameters(const ScriptTag& tag);

// One actual slider owner; Runtime supplies its Scene identity and shared input.
// No borrowed callbacks or Lua execution live here. Replacement/deletion drops
// this owner's drag state and immutable image leases.
class UiSlider final {
public:
    // Native standalone/default branch: two separate empty controls from the
    // same property factory, zero scalar range, no image reads or callbacks.
    explicit UiSlider(std::shared_ptr<LayerPropertyOwners> properties);
    UiSlider(SliderParameters parameters, std::shared_ptr<const RgbaImage> background,
             std::shared_ptr<const RgbaImage> controller, std::int32_t initial_value,
             std::shared_ptr<LayerPropertyOwners> properties = {});
    ~UiSlider();
    UiSlider(const UiSlider&) = default; // Project observation/staging lease.
    UiSlider(UiSlider&&) noexcept = default;
    UiSlider& operator=(const UiSlider& source); // Actual same-type assignment.
    // Project transfer of the prepared input lease; unrelated receiver work is
    // cancelled before replacing its children. This is not native assignment.
    UiSlider& operator=(UiSlider&& source) noexcept;
    UiSlider clone(bool copy) const;
    bool initialized() const noexcept { return initialized_; }
    LayerPropertyView background_owner() const noexcept { return background_owner_; }
    LayerPropertyView controller_owner() const noexcept { return controller_owner_; }
    void set_callback(const OwnedSliderCallback& callback) { callback_.assign_copy(callback); }
    OwnedSliderCallback copy_callback() const { return callback_.clone(); }
    const OwnedSliderCallback& callback() const noexcept { return callback_; }
    std::shared_ptr<LayerPropertyOwners> property_factory() const noexcept { return properties_; }
    const SliderParameters& parameters() const noexcept { return parameters_; }
    bool dragging() const noexcept { return dragging_; }
    void cancel_drag() noexcept { dragging_ = false; }
    Point controller_origin() const;
    // Uses raw pixel centers and the same composed stage transform as drawing.
    // A changed drag sample emits onslide even if integer truncation or clamping
    // leaves the callback value unchanged. Release cancels without an event.
    std::optional<SliderChange> execute(const InputSnapshot& input,
        Affine2D stage_transform = {}, bool enabled = true);
    // Runtime stages this alongside its variable/Scene candidate. No shared
    // child changes until commit_controller_change; cloning pending work is
    // outside the live Clone contract. Tokens preserve the real child alias.
    std::optional<SliderChange> stage_execute(const InputSnapshot& input,
        Affine2D stage_transform = {}, bool enabled = true);
    bool can_commit_controller_change() const noexcept;
    bool commit_controller_change() noexcept;
    std::vector<DrawQuad> draw_quads() const;
private:
    std::shared_ptr<LayerPropertyOwners> properties_;
    LayerPropertyView background_owner_, controller_owner_;
    SliderParameters parameters_;
    std::shared_ptr<const RgbaImage> background_, controller_;
    Point controller_origin_;
    float travel_ = 0, span_ = 0, last_drag_sample_ = 0;
    bool dragging_ = false;
    bool initialized_ = false;
    OwnedSliderCallback callback_; // Explicitly retired before child/factory leases.
    struct ControllerStage;
    std::shared_ptr<ControllerStage> pending_controller_;
};

// Null denotes a missing image. A malformed image, reader failure or unsupported
// travel/range throws before any live Scene/tree/variable is modified.
std::optional<UiSlider> prepare_slider(const ScriptTag& tag, const SliderImageReader& reader,
                                     std::int32_t initial_value,
                                     std::shared_ptr<LayerPropertyOwners> properties = {});
} // namespace selenis
