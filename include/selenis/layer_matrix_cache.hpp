// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "render_types.hpp"
namespace selenis {
struct LayerMatrixCacheState { Affine2D forward, inverse; };
// Native UpdateMatrix is a phase operation. Setters change held properties;
// hit/listener queries continue to read this previous completed matrix.
class LayerMatrixCache final {
public:
 LayerMatrixCache()=default;
 explicit LayerMatrixCache(LayerMatrixCacheState state);
 const LayerMatrixCacheState& read() const noexcept { return state_; }
 void update(Affine2D forward);
private:
 LayerMatrixCacheState state_;
};
void validate_layer_matrix_cache(const LayerMatrixCacheState&);
bool default_layer_matrix_cache(const LayerMatrixCacheState&) noexcept;
} // namespace selenis
