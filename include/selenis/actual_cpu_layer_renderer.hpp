// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/layer_group_owner.hpp"
#include "selenis/scene.hpp"
#include "selenis/surfaces.hpp"
#include <memory>
#include <stdexcept>
#include <thread>

namespace selenis {
class SceneSurfaceOutputPublication; // Root's private joint-output API.
// A real Bridge CPU render service. Group's renderer lease retains the exact
// SurfaceCache used by ordinary image and offscreen output consumers, and this
// object runs that same Scene pipeline. An optional, separately typed real GPU
// backend executes raw passes; this coordinator is not a GPU/reset/JNI owner.
class ActualCpuLayerRenderer final : public LayerRendererOwner {
public:
    explicit ActualCpuLayerRenderer(std::shared_ptr<SurfaceCache> outputs,
            std::shared_ptr<SceneIntermediateRenderer> intermediate = {})
        : outputs_(std::move(outputs)), intermediate_(std::move(intermediate)), thread_(std::this_thread::get_id()) {
        if (!outputs_) throw std::invalid_argument("CPU layer renderer requires the actual output source authority");
    }
    const std::shared_ptr<SurfaceCache>& sources() const noexcept { return outputs_; }
    void retire() noexcept { retired_=true; }
    DrawList flatten(const Scene& scene,unsigned width,unsigned height,Color clear,
            const SceneContent& content,const std::vector<DrawQuad>& overlay,
            const SceneAttachments& attachments,SceneRasterCache* cache,
            SceneSurfaceOutputPublication* publication) const {
        if (retired_) throw std::logic_error("CPU layer renderer generation is retired");
        if (std::this_thread::get_id()!=thread_)
            throw std::logic_error("CPU layer renderer requires its construction thread");
        // All output registration/raster work and draw validation precede the
        // trusted consumer prepare/precheck/publish phase. Root's joint API
        // preserves both allocation/source identity and old-source retirement.
        return scene.flatten_surface_outputs(width,height,clear,content,overlay,
            attachments,*outputs_,cache,publication,intermediate_);
    }
private:
    std::shared_ptr<SurfaceCache> outputs_;
    std::shared_ptr<SceneIntermediateRenderer> intermediate_;
    std::thread::id thread_;
    bool retired_=false;
};
} // namespace selenis
