// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/portable_layer_timeline.hpp"
#include <utility>

namespace selenis {
// Private implementation bridge to the existing scheduler, never a wire value.
class PortableLayerTimelineAccess final {
public:
    static std::pair<float, float> endpoints(const LayerTweenRequest& request);
    static std::size_t completion_charge(const LayerTweenRequest& request);
    static PortableLayerTimelineState capture(const LayerTimeline& timeline,
        const PortableSceneCaptureBindings& captured, PortableLayerTimelineCaptureBindings* captured_activity);
    static LayerTimelineUpdate stage(LayerTimeline& target,
        const PortableLayerTimelineState& state, const PortableSceneBindings& bindings,
        PortableLayerTimelineImportBindings* imported_activity);
};
} // namespace selenis
