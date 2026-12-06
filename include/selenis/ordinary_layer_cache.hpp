// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "render_types.hpp"
#include <array>
namespace selenis {
// One actual ordinary property owns one completed foreground cache. A display
// borrows this cell; failed or abandoned displays leave the previous alias intact.
// Sources/pixels are shared by copied properties, while publication cells are not.
class PreparedOrdinaryMaskDraws;
class OrdinaryLayerCacheOwner final {
public:
    std::shared_ptr<const RgbaImage> image() const noexcept { return image_; }
    const DrawQuad* retained_input() const noexcept { return key_ ? &*key_ : nullptr; }
    void restore(std::shared_ptr<const RgbaImage> image) noexcept { image_=std::move(image);key_.reset(); }
private:
    friend class PreparedOrdinaryLayerCaches;
    std::shared_ptr<const RgbaImage> image_;
    std::optional<DrawQuad> key_;
    PixelRect area_;
    bool transformed_=false;
};
class PreparedOrdinaryLayerCaches final {
public:
    PreparedOrdinaryLayerCaches(const DrawList&, const PreparedOrdinaryMaskDraws&, RenderLimits);
    ~PreparedOrdinaryLayerCaches();
    PreparedOrdinaryLayerCaches(const PreparedOrdinaryLayerCaches&)=delete;
    PreparedOrdinaryLayerCaches& operator=(const PreparedOrdinaryLayerCaches&)=delete;
    // The actual raster supplies its clipped target rectangle. No second draw
    // or source read occurs. Empty/hidden draws keep their preceding cache.
    void begin(const DrawQuad&, PixelRect area);
    std::array<unsigned char,4> capture(const DrawQuad&,int x,int y,
        const std::array<unsigned char,4>& foreground);
    // All fallible work precedes publication; old pixel aliases stay in entries
    // until the caller leaves its normal raster safe point.
    void publish() noexcept;
private:
    struct Data;
    std::unique_ptr<Data> data_;
};
} // namespace selenis
