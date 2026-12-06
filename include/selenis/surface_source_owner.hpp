// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "render_types.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>

namespace selenis {
// Declared by a real source producer. Encoded PNG gray provenance and an RGBA
// sample's channel values do not select this storage format.
enum class SurfaceSourceFormat : unsigned { gray8 = 0, rgbx = 1, rgba = 2 };
class SurfaceSourceOwner;
using SurfaceSource = std::shared_ptr<SurfaceSourceOwner>;

// Revision is captured together with the corresponding pixel alias. A retained
// raster key must compare this value, rather than reread a live owner revision.
struct SurfaceSourceSample {
    std::shared_ptr<const SurfaceSourceOwner> owner;
    std::uint64_t revision = 0;
    SurfaceSourceFormat format = SurfaceSourceFormat::rgba;
    unsigned width = 0, height = 0;
    std::size_t row_bytes = 0;
    std::shared_ptr<const RgbaImage> rgba;
    std::shared_ptr<const OrdinaryMaskImage> gray;
};

// One source identity and real mutable allocation, exposed through const pixel
// aliases. Pixel access and editing-state observation are serial on the
// creation thread. SurfaceCache owns edit preparation and budget admission.
// Manager leases, cache aliases and retained pixel ownership are separate.
class SurfaceSourceOwner final : public std::enable_shared_from_this<SurfaceSourceOwner> {
public:
    static SurfaceSource from_rgba(RgbaImage image, SurfaceSourceFormat format,
                                   ImageLimits limits = {});
    // A dense, independently owned format-0 producer. Cache-backed gray views
    // with retained_source_bytes require their own source-retention protocol.
    static SurfaceSource from_gray(OrdinaryMaskImage image, RenderLimits limits = {});
    ~SurfaceSourceOwner();
    SurfaceSourceOwner(const SurfaceSourceOwner&) = delete;
    SurfaceSourceOwner& operator=(const SurfaceSourceOwner&) = delete;
    const void* identity() const noexcept;
    bool same_owner(const SurfaceSourceOwner& other) const noexcept;
    std::uint64_t revision() const noexcept;
    // Serial owner only; an atomic revision does not make pixel/state queries
    // callable from another thread while an edit is changing the live backing.
    bool editing() const noexcept;
    SurfaceSourceFormat format() const noexcept;
    unsigned width() const noexcept;
    unsigned height() const noexcept;
    std::size_t row_bytes() const noexcept;
    std::size_t pixel_bytes() const noexcept;
    // Serial metadata identity of the current retained allocation, for charge
    // deduplication with an already held immutable Image. While editing it may
    // identify COW working storage or the unshared source's previous backing;
    // it does not expose pixels or make that revision a completed sample.
    const void* pixel_backing_identity() const noexcept;
    std::size_t metadata_bytes() const noexcept;
    std::shared_ptr<const RgbaImage> rgba_image() const;
    std::shared_ptr<const OrdinaryMaskImage> gray_image() const;
    SurfaceSourceSample sample() const;
private:
    friend class SurfaceCache;
    struct Data;
    static SurfaceSource from_owned_rgba(std::shared_ptr<RgbaImage> image,
                                         SurfaceSourceFormat format, ImageLimits limits);
    static std::size_t rgba_metadata_bytes() noexcept;
    bool on_owner_thread() const noexcept;
    bool owns_rgba(const RgbaImage* image) const noexcept;
    bool belongs_to(const std::shared_ptr<void>& authority) const noexcept;
    bool can_bind_to(const std::shared_ptr<void>& authority) const noexcept;
    void bind_authority(const std::shared_ptr<void>& authority);
    void begin_edit();
    void finish_edit(std::shared_ptr<RgbaImage> pixels, bool changed) noexcept;
    explicit SurfaceSourceOwner(std::unique_ptr<Data>) noexcept;
    void require_owner() const;
    std::unique_ptr<Data> data_;
};
} // namespace selenis
