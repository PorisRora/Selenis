// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/layer_group_owner.hpp"
#include <memory>

namespace selenis {
// Runtime implements only the Scene/event adapter. Its existing publication,
// budget and safe-point owners remain the authority; this is not a lifecycle.
// A prepare must not publish, invoke Lua/providers, or change bank selectors.
// After the corresponding Group commit, commit_prepared is nonthrowing.
class ActualGroupProjectionBridge {
public:
    virtual ~ActualGroupProjectionBridge() = default;
    virtual void prepare_surface(const std::shared_ptr<LayerGroupOwner>& receiver,
                                 const LayerGroupSurfaceEdit& edit) = 0;
    virtual void prepare_next(const std::shared_ptr<LayerGroupOwner>& receiver,
                              const LayerGroupPublication& edit) = 0;
    virtual void commit_prepared() noexcept = 0;
};
}
