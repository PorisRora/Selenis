// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "surface_source_owner.hpp"
#include <memory>
#include <vector>

namespace selenis {
// The source is always a dense gray mask. Format 0/2 selects the DERIVED
// output allocation: one byte, or alpha of a real RGBA allocation.
class OrdinaryMaskTransitionOwner final {
public:
    struct Prepared {
        std::shared_ptr<const OrdinaryMaskImage> source;
        int vague = -1, step = 0;
        SurfaceSourceFormat format = SurfaceSourceFormat::gray8;
        SurfaceSource output;
    };
    Prepared prepare(std::shared_ptr<const OrdinaryMaskImage> source, int vague, int step,
                     SurfaceSourceFormat format, RenderLimits limits = {},
                     std::size_t allocation_budget = std::size_t(-1)) const;
    void publish(const Prepared&) noexcept;
    SurfaceSource derived_surface() const noexcept;
private:
    std::weak_ptr<const OrdinaryMaskImage> source_;
    int vague_ = -1, step_ = 0;
    SurfaceSourceFormat format_ = SurfaceSourceFormat::gray8;
    SurfaceSource output_;
};
// The two real CPU consumers share preparation; no GLES input is rewritten.
// All owning candidates survive through sampling. Publication happens only
// after the caller finishes its successful raster pass.
class PreparedOrdinaryMaskDraws final {
public:
    explicit PreparedOrdinaryMaskDraws(const DrawList&, RenderLimits = {});
    const SurfaceSourceSample* sample(const DrawQuad&) const noexcept;
    void publish() noexcept;
private:
    struct Entry {
        std::shared_ptr<OrdinaryMaskTransitionOwner> owner;
        OrdinaryMaskTransitionOwner::Prepared prepared;
        SurfaceSourceSample sample;
    };
    const DrawQuad* first_ = nullptr;
    std::vector<Entry> entries_;
};
long double sample_ordinary_mask_transition(const SurfaceSourceSample&, long double x, long double y);
} // namespace selenis
