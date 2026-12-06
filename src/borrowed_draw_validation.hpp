// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/render_types.hpp"
#include <functional>
namespace selenis::detail {
// Call-only validation input. The caller keeps the complete graph/resources
// alive and unchanged for this pure operation; no owning lease escapes.
struct BorrowedDrawQuad {
    const RgbaImage* image;
    const Affine2D& transform;
    const FloatRect& bounds;
    const std::optional<PixelRect>& source;
    const Color& tint;
    const std::optional<PixelRect>& clip;
    Sampling sampling;
    const LayerShaderDrawBinding* shader;
    const RuleTransitionDraw* rule_transition;
    const OrdinaryMaskImage* ordinary_mask;
    const LayerRenderStyle& style;
    const std::optional<FloatRect>& source_rectangle;
    unsigned surface_format;
    bool source_owner,captured_source_revision;
    // Only an encapsulated Scene entry may supply a receipt for its owned
    // style/sampling/geometry and exact inherited transform/tint/clip. Resource
    // identities, dimensions, pixels, capacities and aggregate budgets are
    // always checked. Public DrawList callers never supply a receipt.
    bool scalar_valid=false;
    bool* scalar_receipt=nullptr;
};
inline BorrowedDrawQuad borrow_draw_quad(const DrawQuad& q) {
    return {q.image.get(),q.transform,q.bounds,q.source,q.tint,q.clip,q.sampling,
        q.shader.get(),q.rule_transition?&*q.rule_transition:nullptr,q.ordinary_mask.get(),
        q.style,q.source_rectangle,q.surface_format,bool(q.source_owner),bool(q.captured_source_revision)};
}
void validate_transformed_bounds(const Affine2D& transform,const FloatRect& bounds);
using BorrowedDrawReader=std::function<BorrowedDrawQuad(std::size_t)>;
void validate_borrowed_draw_list(unsigned width,unsigned height,Color clear,std::size_t count,
    RenderLimits,const BorrowedDrawReader&);
}
