// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/layer_matrix_cache.hpp"
#include <cmath>
#include <limits>
#include <stdexcept>
namespace selenis {
namespace {
bool same(Affine2D a,Affine2D b)noexcept{return a.a==b.a && a.b==b.b && a.c==b.c && a.d==b.d && a.tx==b.tx && a.ty==b.ty;}
}
void validate_layer_matrix_cache(const LayerMatrixCacheState& state){
 for(const auto& m:{state.forward,state.inverse})for(double value:{m.a,m.b,m.c,m.d,m.tx,m.ty})
  if(!std::isfinite(value) || std::abs(value)>std::numeric_limits<float>::max())
   throw std::invalid_argument("held layer matrix exceeds finite float domain");
 // Do not recompute an inverse during restore: the held forward and inverse
 // are evidence of the completed phase, not the pending scalar properties.
}
bool default_layer_matrix_cache(const LayerMatrixCacheState& state)noexcept{
 return same(state.forward,{}) && same(state.inverse,{});
}
LayerMatrixCache::LayerMatrixCache(LayerMatrixCacheState state):state_(state){validate_layer_matrix_cache(state_);}
void LayerMatrixCache::update(Affine2D forward){
 for(auto* v:{&forward.a,&forward.b,&forward.c,&forward.d,&forward.tx,&forward.ty})*v=static_cast<float>(*v);
 if(same(state_.forward,forward))return;
 // The fixed UpdateMatrix body uses float arithmetic, fma, an exact zero
 // determinant branch, and an epsilon-to-zero cleanup of the resulting inverse.
 Affine2D inverse=forward;
 const float a=forward.a,b=forward.b,c=forward.c,d=forward.d,tx=forward.tx,ty=forward.ty;
 const float determinant=std::fma(a,d,-c*b);
 if(determinant!=0){
  const float scale=1.0f/determinant;
  const auto clean=[](float value){return std::abs(value)<std::numeric_limits<float>::epsilon()?0.0f:value;};
  inverse={clean(d*scale),clean(-b*scale),clean(-c*scale),clean(a*scale),
   clean(std::fma(c,ty,-tx*d)*scale),clean(std::fma(b,tx,-a*ty)*scale)};
 }
 LayerMatrixCacheState next{forward,inverse};validate_layer_matrix_cache(next);state_=next;
}
} // namespace selenis
