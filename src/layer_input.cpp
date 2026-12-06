// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/layer_input.hpp"
#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace selenis {
void LayerInput::copy_bindings_from(const LayerInput& source) {
    bindings_ = source.bindings_;
    slots_ = source.slots_;
    bytes_ = source.bytes_;
}
void LayerInput::swap_bindings(LayerInput& other) noexcept {
    bindings_.swap(other.bindings_);
    std::swap(slots_, other.slots_);
    std::swap(bytes_, other.bytes_);
}
namespace {
void validate_type(unsigned type) {
    if (type >= LayerInput::types)
        throw std::invalid_argument("layer input supports only project types 0..2; types 3..5 are unsupported");
}
void validate_scene_size(const Scene& scene) {
    if (scene.size() > LayerInput::maximum_nodes)
        throw std::length_error("layer input scene exceeds project 4096-node bound");
}
bool drawable(const SceneNode& node) {
    return node.kind == SceneNodeKind::solid || node.kind == SceneNodeKind::image;
}
using Real = long double;
Real difference(Real a, Real b, Real c, Real d) {
    const Real first = a * b, second = c * d;
    return (first - second) + (std::fma(a, b, -first) - std::fma(c, d, -second));
}
bool hit(const DrawQuad& quad, Point point) {
    const auto& bounds = quad.bounds;
    if (bounds.width == 0 || bounds.height == 0) return false;
    if (quad.image && quad.source && (quad.source->width == 0 || quad.source->height == 0)) return false;
    if (quad.clip) {
        const auto& clip = *quad.clip;
        if (point.x < Real(clip.x) || point.x >= Real(clip.x) + clip.width
            || point.y < Real(clip.y) || point.y >= Real(clip.y) + clip.height) return false;
    }
    const auto& transform = quad.transform;
    const Real scale = std::max({std::abs(Real(transform.a)), std::abs(Real(transform.b)),
                                std::abs(Real(transform.c)), std::abs(Real(transform.d))});
    if (scale == 0) return false;
    const Real a = Real(transform.a) / scale, b = Real(transform.b) / scale;
    const Real c = Real(transform.c) / scale, d = Real(transform.d) / scale;
    const Real denominator = scale * difference(a, d, b, c);
    if (denominator == 0 || !std::isfinite(denominator)) return false;
    const Real x = Real(point.x) - transform.tx, y = Real(point.y) - transform.ty;
    const Real local_x = difference(d, x, c, y) / denominator;
    const Real local_y = difference(a, y, b, x) / denominator;
    return std::isfinite(local_x) && std::isfinite(local_y)
        && local_x >= bounds.x && local_x < Real(bounds.x) + bounds.width
        && local_y >= bounds.y && local_y < Real(bounds.y) + bounds.height;
}
}

LayerInput::LayerInput(const Scene& scene, LayerInputLimits limits) : scene_(scene), limits_(limits) {
    if (!limits.max_bound_nodes || limits.max_bound_nodes > maximum_nodes
        || !limits.max_event_bytes || limits.max_event_bytes > maximum_event_bytes)
        throw std::invalid_argument("layer input limits must be positive and within project bounds");
    validate_scene_size(scene_);
}

void LayerInput::bind(SceneNodeId node, unsigned type, const EventRecord& event, bool repeated) {
    validate_type(type);
    const auto bytes = validate_event(event);
    validate_scene_size(scene_);
    if (!scene_.contains(node) || !drawable(scene_.node(node)))
        throw std::invalid_argument("layer input binding requires a current solid or image node");
    // Recheck metadata and inherited geometry without rasterizing offscreen groups.
    (void)scene_.drawable_geometry();
    const auto found = bindings_.find(node);
    const auto old_bytes = found != bindings_.end() && found->second.slots[type]
        ? found->second.slots[type]->bytes : 0;
    if (bytes > limits_.max_event_bytes - (bytes_ - old_bytes))
        throw std::length_error("layer input event payload byte budget exceeded");
    if (found == bindings_.end() && bindings_.size() == limits_.max_bound_nodes)
        throw std::length_error("layer input bound node budget exceeded");
    std::optional<Binding> staged{Binding{event, repeated, bytes}};
    static_assert(std::is_nothrow_swappable<decltype(staged)>::value,
                  "validated layer binding publication must not throw");
    if (found == bindings_.end()) {
        NodeBindings entry;
        entry.slots[type].swap(staged);
        bindings_.emplace(node, std::move(entry));
        ++slots_;
    } else {
        const bool replacing = bool(found->second.slots[type]);
        found->second.slots[type].swap(staged);
        if (!replacing) ++slots_;
    }
    bytes_ = bytes_ - old_bytes + bytes;
}

void LayerInput::erase(SceneNodeId node, unsigned type) {
    validate_type(type);
    const auto found = bindings_.find(node);
    if (found == bindings_.end() || !found->second.slots[type]) return;
    bytes_ -= found->second.slots[type]->bytes;
    --slots_;
    found->second.slots[type].reset();
    if (std::none_of(found->second.slots.begin(), found->second.slots.end(),
                     [](const auto& slot) { return bool(slot); })) bindings_.erase(found);
}

void LayerInput::erase_nodes(const std::vector<SceneNodeId>& nodes) noexcept {
    for (const auto id : nodes) {
        const auto found = bindings_.find(id);
        if (found == bindings_.end()) continue;
        for (const auto& slot : found->second.slots)
            if (slot) { bytes_ -= slot->bytes; --slots_; }
        bindings_.erase(found);
    }
}

std::vector<LayerProducedEvent> LayerInput::produce(const InputSnapshot& input) {
    validate_input(input);
    validate_scene_size(scene_);
    if (bindings_.empty()) return {};
    // Logical IDs survive offscreen composition; final draw commands do not
    // correspond one-to-one with the solid/image nodes that own input bindings.
    const auto geometry = scene_.drawable_geometry();
    struct NextHit { SceneNodeId node; bool hit; };
    std::vector<SceneNodeId> removed;
    for (const auto& binding : bindings_) {
        if (!scene_.contains(binding.first) || !drawable(scene_.node(binding.first)))
            removed.push_back(binding.first);
    }
    std::vector<NextHit> next;
    next.reserve(bindings_.size());
    for (const auto& item : geometry) {
        // Hidden descendants remain in the snapshot so a previous hit can leave.
        if (bindings_.find(item.id) != bindings_.end())
            next.push_back({item.id, item.visible && hit(item.quad, input.mouse)});
    }
    const bool clicked = query_key(input, 1, KeyQuery::decide);
    std::vector<LayerProducedEvent> result;
    result.reserve(slots_);
    for (auto it = next.rbegin(); it != next.rend(); ++it) {
        const auto& binding = bindings_.at(it->node);
        const auto emit = [&](unsigned type) {
            const auto& slot = binding.slots[type];
            if (slot) result.push_back({type, slot->repeated, slot->event});
        };
        if (it->hit && clicked) emit(0);
        if (it->hit && !binding.hit) emit(1);
        if (!it->hit && binding.hit) emit(2);
    }
    // Nothing above calls user code. Commit only after the entire owned batch exists.
    for (const auto& state : next) bindings_.at(state.node).hit = state.hit;
    for (const auto node : removed) {
        const auto found = bindings_.find(node);
        for (const auto& slot : found->second.slots) {
            if (slot) { bytes_ -= slot->bytes; --slots_; }
        }
        bindings_.erase(found);
    }
    return result;
}
} // namespace selenis
