// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/scene.hpp"
namespace selenis::detail {
// Only internal builders hand over an owned vector which has never escaped.
// Aliasing another pointer into the same control block does not qualify it.
struct FrozenEnvelopeDeleter {
    const SceneLogicalEnvelope* identity;
    void operator()(const SceneLogicalEnvelope* value) const noexcept { delete value; }
};
inline std::shared_ptr<const SceneLogicalEnvelope> immutable_envelope(SceneLogicalEnvelope value) {
    const auto* p=new const SceneLogicalEnvelope(std::move(value));
    return {p,FrozenEnvelopeDeleter{p}};
}
inline bool envelope_is_immutable(const std::shared_ptr<const SceneLogicalEnvelope>& value) noexcept {
    const auto* owner=std::get_deleter<FrozenEnvelopeDeleter>(value);
    return owner && owner->identity==value.get();
}
}
