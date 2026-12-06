// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/render_types.hpp"
#include "selenis/image_loader.hpp"
#include <functional>
#include <memory>

namespace selenis {
// Owned straight RGBA8 converted from an associated PixelFrame. The optional
// synchronous renderer must return that frame format, not a raw Surface target,
// and must not mutate/reenter Runtime. Empty keeps the original CPU path.
// No aliases to next's images, clock or Scene state survive.
std::shared_ptr<const RgbaImage> make_transition_snapshot(
    const DrawList& next, RenderLimits limits = {},
    const std::function<PixelFrame(const DrawList&,RenderLimits)>& renderer = {},
    const std::function<std::optional<RgbaImage>(const DrawList&,RenderLimits)>& straight_surface = {});

// Appends an identity, full-frame source-over overlay and validates the complete
// list, including alpha-zero resources. Retain the live list until this succeeds;
// passing an rvalue transfers its contents before this function is entered.
// At alpha one, transparent snapshot pixels still expose current. Publishing
// next after transition completion belongs to the caller.
DrawList append_transition_snapshot(
    DrawList current, const std::shared_ptr<const RgbaImage>& snapshot,
    float alpha, RenderLimits limits = {});

// Exact immutable draw-resource identities and metadata, without pixel copies.
// The caller must keep ordinary frame advancement and construct its live list.
bool equivalent_transition_frame(const DrawList& first, const DrawList& second) noexcept;

// Owner-only candidate resource reads. The supported rule source is an 8-bit
// grayscale PNG without transparency; its gray samples are tiled, not scaled,
// once into immutable stage-size byte storage. No image alpha is used as gray.
std::shared_ptr<const RuleTransitionMask> load_rule_transition_mask(
    const Resources& resources, std::string_view key, unsigned width, unsigned height,
    ImageLoadLimits image_limits = {}, RenderLimits render_limits = {});

// Shares the prepared rule and snapshot; only step/vague metadata changes.
// vague=0 is explicitly outside the first CPU/GLES shared supported domain.
DrawList append_rule_transition_snapshot(
    DrawList current, const std::shared_ptr<const RgbaImage>& snapshot,
    const std::shared_ptr<const RuleTransitionMask>& mask,
    int step, unsigned vague, RenderLimits limits = {});
} // namespace selenis
