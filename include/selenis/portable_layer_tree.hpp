// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "layer_tree.hpp"
#include "portable_scene.hpp"
#include <memory>

namespace selenis {
struct PortableLayerTreeEntry {
    std::string name;
    PortableSceneNodeId id = 0, parent = 0;
    std::int32_t sibling = 0;
    LayerTreeKind kind = LayerTreeKind::group;
    Point anchor;
    std::string sibling_name;
};
// Original archive values, not an official save format or in-process token.
struct PortableLayerTreeState {
    static constexpr std::uint32_t current_version = 1;
    std::uint32_t version = current_version;
    std::vector<PortableLayerTreeEntry> entries;
    PortableSceneNodeId next_archive_id = 1;
    // Allocation-history counter only. Node references always use archive IDs.
    std::uint64_t allocation_high_water = 1;
};
struct PortableLayerTreeLimits {
    static constexpr std::size_t maximum_payload_bytes = 8 * 1024 * 1024;
    std::size_t payload_bytes = maximum_payload_bytes;
    LayerTreeLimits tree;
};
// Process-local staged ownership only; never encoded into the archive.
class PortableLayerTreeImport final {
public:
    PortableLayerTreeImport();
    ~PortableLayerTreeImport();
    PortableLayerTreeImport(PortableLayerTreeImport&&) noexcept;
    PortableLayerTreeImport& operator=(PortableLayerTreeImport&&) noexcept;
    PortableLayerTreeImport(const PortableLayerTreeImport&) = delete;
    PortableLayerTreeImport& operator=(const PortableLayerTreeImport&) = delete;
    bool valid() const noexcept;
private:
    friend class PortableLayerTreeAccess;
    struct Data;
    std::unique_ptr<Data> data_;
};
// Scene capture must already cover every entry. Current/next share a logical
// namespace context, preserving aliases and retired-current/new-next identities.
PortableLayerTreeState export_portable_layer_tree_state(const LayerTree& tree,
    const PortableSceneCaptureBindings& captured, PortableLayerTreeLimits limits = {});
// Bindings may cover the complete current/next/message union. Every referenced
// archive ID requires one positive fresh ID; the whole supplied map is injective.
// No node, Scene, input or animation is published by preparation.
PortableLayerTreeImport prepare_portable_layer_tree_import(LayerTree& target,
    const PortableLayerTreeState& state, const PortableSceneBindings& bindings,
    PortableLayerTreeLimits limits = {});
bool can_commit_portable_layer_tree_import(const LayerTree& target,
    const PortableLayerTreeImport& prepared) noexcept;
bool commit_portable_layer_tree_import(LayerTree& target,
    PortableLayerTreeImport&& prepared) noexcept;
std::size_t portable_layer_tree_payload_bytes(const PortableLayerTreeState& state,
    PortableLayerTreeLimits limits = {});
std::string encode_portable_layer_tree_state(const PortableLayerTreeState& state,
    PortableLayerTreeLimits limits = {});
PortableLayerTreeState decode_portable_layer_tree_state(std::string_view payload,
    PortableLayerTreeLimits limits = {});
} // namespace selenis
