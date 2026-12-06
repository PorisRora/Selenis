// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/portable_scene.hpp"
#include <algorithm>
#include <limits>
#include <set>
#include <stdexcept>
#include <string>

namespace selenis::portable_layer_detail {
inline constexpr std::size_t maximum_union_ids = 2 * Scene::maximum_checkpoint_nodes;
inline void validate_capture(const PortableSceneCaptureBindings& captured) {
    if (!captured.next_id || captured.next_id > maximum_union_ids + 1
        || captured.nodes.size() > maximum_union_ids)
        throw std::length_error("portable layer capture identity budget exceeded");
    std::set<PortableSceneNodeId> ids;
    for (const auto& entry : captured.nodes)
        if (!entry.first || entry.first == std::numeric_limits<SceneNodeId>::max()
            || !entry.second || entry.second >= captured.next_id || !ids.insert(entry.second).second)
            throw std::invalid_argument("portable layer capture mapping is not positive/injective");
}
inline SceneNodeId validate_bindings(const PortableSceneBindings& bindings) {
    if (bindings.nodes.size() > maximum_union_ids)
        throw std::length_error("portable layer fresh identity budget exceeded");
    std::set<SceneNodeId> ids;
    SceneNodeId high_water = 1;
    for (const auto& entry : bindings.nodes) {
        if (!entry.first || entry.first > maximum_union_ids || !entry.second
            || entry.second == std::numeric_limits<SceneNodeId>::max() || !ids.insert(entry.second).second)
            throw std::invalid_argument("portable layer fresh mapping is not positive/injective");
        high_water = std::max(high_water, entry.second + 1);
    }
    return high_water;
}
inline PortableSceneNodeId captured_id(const PortableSceneCaptureBindings& captured, SceneNodeId id,
                                       const char* consumer = "layer") {
    if (!id) return 0;
    const auto found = captured.nodes.find(id);
    if (found == captured.nodes.end())
        throw std::invalid_argument(std::string("portable ") + consumer + " identity "
            + std::to_string(id) + " is absent from captured Scene union");
    return found->second;
}
inline SceneNodeId fresh_id(const PortableSceneBindings& bindings, PortableSceneNodeId id) {
    if (!id) return scene_root;
    const auto found = bindings.nodes.find(id);
    if (found == bindings.nodes.end())
        throw std::invalid_argument("portable layer archive identity has no fresh Scene binding");
    return found->second;
}
} // namespace selenis::portable_layer_detail
