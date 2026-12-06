// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "contracts.hpp"
#include "events.hpp"
#include "scene.hpp"
#include <array>
#include <cstddef>
#include <map>
#include <optional>
#include <vector>

namespace selenis {
struct LayerProducedEvent {
    unsigned type = 0;
    bool repeated = false; // The listener bool, not a generated repeat pulse.
    EventRecord event;
};

struct LayerInputLimits {
    std::size_t max_bound_nodes = 4096;
    std::size_t max_event_bytes = 4 * 1024 * 1024;
};

// Serial owner component. Scene must outlive this object. Geometry-only hits;
// project type 0 = key-1 decide, 1 = enter, 2 = leave. No native hit parity.
class LayerInput final {
public:
    static constexpr std::size_t maximum_nodes = 4096;
    static constexpr unsigned types = 3;
    static constexpr std::size_t maximum_event_bytes = 4 * 1024 * 1024;
    explicit LayerInput(const Scene& scene, LayerInputLimits limits = {});
    LayerInput(const LayerInput&) = delete;
    LayerInput& operator=(const LayerInput&) = delete;
    LayerInput(LayerInput&&) = delete;
    LayerInput& operator=(LayerInput&&) = delete;

    // Current solid/image nodes only; replacement preserves the node's hit state.
    void bind(SceneNodeId node, unsigned type, const EventRecord& event, bool repeated = false);
    void erase(SceneNodeId node, unsigned type); // Missing registrations are harmless.
    // Retired identities lose all live slots/hit state at a no-allocation boundary.
    void erase_nodes(const std::vector<SceneNodeId>& nodes) noexcept;
    void copy_bindings_from(const LayerInput& source);
    void swap_bindings(LayerInput& other) noexcept;
    std::size_t size() const noexcept { return slots_; }
    std::size_t byte_count() const noexcept { return bytes_; }
    bool has_bindings(SceneNodeId node) const noexcept {
        const auto found = bindings_.find(node);
        if (found == bindings_.end()) return false;
        for (const auto& slot : found->second.slots) if (slot) return true;
        return false;
    }

    // Owned batch, topmost draw order first; each hit node independently emits.
    // Validation/allocation failures leave registrations and hit state unchanged.
    std::vector<LayerProducedEvent> produce(const InputSnapshot& input);

private:
    struct Binding {
        EventRecord event;
        bool repeated = false;
        std::size_t bytes = 0;
    };
    struct NodeBindings {
        std::array<std::optional<Binding>, types> slots;
        bool hit = false;
    };
    const Scene& scene_;
    LayerInputLimits limits_;
    std::map<SceneNodeId, NodeBindings> bindings_;
    std::size_t slots_ = 0;
    std::size_t bytes_ = 0;
};
} // namespace selenis
