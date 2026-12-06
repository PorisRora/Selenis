// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/layer_group_owner.hpp"
#include "emote_surface.hpp"
#include <optional>
#include <utility>

namespace selenis {
// Actual layer owner. All current/next selection and retirement use the common
// property banks; there is no second path/name -> Player registry.
class LayerEmoteOwner final : public LayerOwnedChild {
public:
    // A cold owner has declared dimensions and a Player before its first Display.
    static std::shared_ptr<LayerEmoteOwner> create(
        std::shared_ptr<LayerPropertyOwners> properties,
        std::shared_ptr<EmoteSurface> surface, LayerPropertyValue initial = {},
        bool current_only = false);
    static std::shared_ptr<LayerEmoteOwner> restore(
        std::shared_ptr<LayerPropertyOwners> properties, std::shared_ptr<EmoteSurface> current_surface,
        LayerPropertyValue current, std::optional<std::pair<std::shared_ptr<EmoteSurface>,
        LayerPropertyValue>> next, bool current_only);
    // Restore subtype payloads on the exact cells already referenced by the
    // imported group's property IDs. An absent next descriptor aliases current.
    static std::shared_ptr<LayerEmoteOwner> restore_aliases(
        std::shared_ptr<LayerPropertyOwners> properties, std::shared_ptr<EmoteSurface> current_surface,
        LayerPropertyView current, std::optional<std::pair<std::shared_ptr<EmoteSurface>,
        LayerPropertyView>> next, bool current_only);
    const void* identity() const noexcept override { return this; }
    LayerPropertyView property(bool pending) const override;
    std::shared_ptr<LayerOwnedChild> clone_owner(bool copy_state) const override;
    LayerPropertyView writable_property();
    LayerPropertyView publish_next() noexcept;
    LayerPropertyBanks stage_rollback() const noexcept { return banks_; }
    void rollback(LayerPropertyBanks& state) noexcept { std::swap(banks_, state); }
    bool current_only() const noexcept { return banks_.current_only(); }
    bool distinct() const noexcept { return banks_.distinct(); }
    std::shared_ptr<EmoteSurface> surface(bool pending) const;
    // Display is an explicit operation; neither property queries nor project
    // sample a clock, advance a Player or render. Failed property publication
    // retains its last published frame, without rolling back Player progress.
    LayerPropertyEdit display(bool pending, const std::function<void(const SceneNode&)>& publish = {}) const;
    void project(Scene&, SceneNodeId parent, SceneNodeId& next_id, bool pending) const override;
    void display_project(Scene&, SceneNodeId, SceneNodeId&, bool,
                         LayerDisplayContext = {}) const override;
    void execute(const LayerChildExecutionContext&) const override;
private:
    LayerEmoteOwner(std::shared_ptr<LayerPropertyOwners>, LayerPropertyBanks);
    LayerPropertyView clone_property(const LayerPropertyView&) const;
    std::shared_ptr<LayerPropertyOwners> properties_;
    LayerPropertyBanks banks_;
};
} // namespace selenis
