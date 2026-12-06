// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <limits>
#include <memory>
#include <utility>

namespace selenis {
class Scene;
class LayerPropertyOwners;
class LayerEventRegistry;

// Serial comparison of a module's owned descriptors, never resource/Scene
// admission. A mutable image, mask, shader, event payload or execution cache can
// change without this version changing. Callers must still validate those at
// their original boundary. Weak identity retains no resource or module owner.
class OwnedMetadataVersion final {
public:
    OwnedMetadataVersion() = default;
    bool cacheable() const noexcept {
        return revision_ != std::numeric_limits<std::uint64_t>::max() && !owner_.expired();
    }
    bool same_as(const OwnedMetadataVersion& other) const noexcept {
        return cacheable() && other.cacheable() && revision_ == other.revision_
            && !owner_.owner_before(other.owner_) && !other.owner_.owner_before(owner_);
    }
private:
    friend class Scene;
    friend class LayerPropertyOwners;
    friend class LayerEventRegistry;
    OwnedMetadataVersion(std::weak_ptr<const void> owner,std::uint64_t revision) noexcept
        : owner_(std::move(owner)),revision_(revision) {}
    std::weak_ptr<const void> owner_;
    std::uint64_t revision_ = 0;
};
}
