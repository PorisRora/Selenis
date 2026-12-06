// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "layer_group_owner.hpp"

namespace selenis {
// Actual CPU glyph child. Its property cell is used by drawing and held queries;
// clone(true) creates another mutable cell while retaining actual pixel sources.
// This owner provides no GPU/reset service or platform context-loss claim.
class TextGlyphOwner final : public LayerOwnedChild {
public:
    static std::shared_ptr<TextGlyphOwner> create(std::shared_ptr<LayerPropertyOwners> properties,
                                                 SceneNode node = {});
    const void* identity() const noexcept override { return this; }
    std::shared_ptr<LayerOwnedChild> clone_owner(bool copy_state) const override;
    LayerPropertyView property(bool pending = false) const override;
    const LayerPropertyOwners& property_owners() const noexcept { return *properties_; }
    // Qualifies this actual factory lineage; does not draw or manufacture cache data.
    bool retains_factory_cache() const noexcept;
    void project(Scene& destination, SceneNodeId parent, SceneNodeId& next_id, bool pending) const override;
private:
    explicit TextGlyphOwner(std::shared_ptr<LayerPropertyOwners> properties);
    void remember_factory_cache() noexcept;
    std::shared_ptr<LayerPropertyOwners> properties_;
    LayerPropertyView property_;
    std::weak_ptr<OrdinaryLayerCacheOwner> factory_cache_owner_;
    std::weak_ptr<const RgbaImage> factory_cache_image_;
    LayerSurfaceAvailability factory_cache_availability_ = LayerSurfaceAvailability::unsupported;
    bool factory_cache_lineage_ = true;
};
struct TextGlyphChildren {
    std::shared_ptr<LayerOwnedChild> ordinary, extra;
};
} // namespace selenis
