// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/scene.hpp"
#include <cstring>
namespace selenis::detail {
inline bool same_scene_double(double a, double b) noexcept {
    return std::memcmp(&a, &b, sizeof(double)) == 0;
}
inline bool same_scene_rect(const FloatRect& a,const FloatRect& b) noexcept {
    return same_scene_double(a.x,b.x) && same_scene_double(a.y,b.y)
        && same_scene_double(a.width,b.width) && same_scene_double(a.height,b.height);
}
inline bool same_scene_rect(const PixelRect& a,const PixelRect& b) noexcept {
    return a.x==b.x && a.y==b.y && a.width==b.width && a.height==b.height;
}
template<class T> bool same_scene_optional_rect(const std::optional<T>& a,const std::optional<T>& b) noexcept {
    return bool(a)==bool(b) && (!a || same_scene_rect(*a,*b));
}
// Compare owned fields and exact resource identities, including signed zero.
// Resource contents remain mutable through other aliases and require the normal
// full graph validation. Keep this proof in sync with every SceneNode field.
inline bool same_scene_node_content(const SceneNode& a,const SceneNode& b) noexcept {
    const auto& x=a.properties; const auto& y=b.properties;
    const auto& m=x.transform; const auto& n=y.transform;
    const auto& i=a.intermediate; const auto& j=b.intermediate;
    const auto& s=a.style; const auto& t=b.style;
    return a.kind==b.kind
        && same_scene_double(m.a,n.a) && same_scene_double(m.b,n.b)
        && same_scene_double(m.c,n.c) && same_scene_double(m.d,n.d)
        && same_scene_double(m.tx,n.tx) && same_scene_double(m.ty,n.ty)
        && same_scene_double(x.tint.r,y.tint.r) && same_scene_double(x.tint.g,y.tint.g)
        && same_scene_double(x.tint.b,y.tint.b) && same_scene_double(x.tint.a,y.tint.a)
        && same_scene_double(x.opacity,y.opacity) && x.visible==y.visible
        && same_scene_optional_rect(x.clip,y.clip)
        && x.transform_active==y.transform_active && same_scene_rect(a.bounds,b.bounds)
        && a.image==b.image && same_scene_optional_rect(a.source,b.source) && a.sampling==b.sampling
        && i.enabled==j.enabled && i.raw_format==j.raw_format
        && same_scene_optional_rect(i.local_extent,j.local_extent)
        && same_scene_optional_rect(i.local_rectangle,j.local_rectangle) && i.mask==j.mask
        && a.shader==b.shader && same_scene_optional_rect(a.requested_source,b.requested_source)
        && a.ordinary_mask==b.ordinary_mask && a.ordinary_mask_transition==b.ordinary_mask_transition
        && a.surface_format==b.surface_format && a.logical_envelope==b.logical_envelope
        && s.mode==t.mode && s.color_key==t.color_key && s.mask_vague==t.mask_vague
        && s.mask_step==t.mask_step && s.negative==t.negative && s.grayscale==t.grayscale
        && same_scene_optional_rect(a.source_rectangle,b.source_rectangle)
        && same_scene_optional_rect(a.requested_source_rectangle,b.requested_source_rectangle)
        && a.surface_layer_use==b.surface_layer_use && a.source_owner==b.source_owner && a.ordinary_cache==b.ordinary_cache && a.matrix_cache==b.matrix_cache;
}
inline bool same_scene_node_state(const SceneNode& a,const SceneNode& b) noexcept {
    return same_scene_node_content(a,b) && a.properties.z==b.properties.z
        && a.properties.sibling_name==b.properties.sibling_name
        && a.properties.sibling_kind==b.properties.sibling_kind
        && a.intermediate_allocation==b.intermediate_allocation;
}
// Refresh keeps the receiver's placement order/allocation, then applies the
// Scene update normalization. Prove that normalization is also a no-op before
// omitting its owning replacement. Mutable resource contents are not covered.
inline bool same_scene_refreshed_node_state(const SceneNode& current,const SceneNode& previous) noexcept {
    return same_scene_node_content(current,previous) && previous.matrix_cache
        && (previous.kind==SceneNodeKind::image ? bool(previous.ordinary_cache) : !previous.ordinary_cache)
        && (previous.kind==SceneNodeKind::group ? bool(previous.intermediate_allocation) : !previous.intermediate_allocation)
        && (!(previous.ordinary_mask || previous.intermediate.mask) || previous.ordinary_mask_transition);
}
}
