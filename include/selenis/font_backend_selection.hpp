// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace selenis {
struct FontBackendSnapshot {
    std::string requested_face, active_face;
    unsigned requested_size = 0;
    std::uint64_t active_identity = 0;
    bool resource_missing = false;
};
// Copying a staged message retains the actual memory face and its FT library.
// Only the rasterizer may create a handle; a snapshot cannot manufacture one.
class FontBackendSelection final {
public:
    const FontBackendSnapshot& snapshot() const noexcept { return snapshot_; }
    std::optional<unsigned> requested_flags() const noexcept { return requested_flags_; }
    std::optional<unsigned> active_size() const noexcept { return active_size_; }
    std::optional<unsigned> active_flags() const noexcept { return active_flags_; }
private:
    friend class FreeTypeFont;
    FontBackendSnapshot snapshot_;
    // Unknown after legacy import; never infer an executed Init with flags zero.
    std::optional<unsigned> requested_flags_;
    // Successful Init attributes belong to the retained backend, independently
    // of a later failed renderer request. Legacy archives do not supply them.
    std::optional<unsigned> active_size_, active_flags_;
    std::shared_ptr<const void> library_;
    std::shared_ptr<void> face_;
};
} // namespace selenis
