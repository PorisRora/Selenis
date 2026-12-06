// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/surface_source_owner.hpp"
#include <atomic>
#include <limits>
#include <stdexcept>
#include <thread>
#include <utility>

namespace selenis {
namespace {
void validate_rgba_source(const RgbaImage& image, ImageLimits limits) {
    if (!limits.max_dimension || !limits.max_rgba_bytes)
        throw std::invalid_argument("source pixel limits must be positive");
    if (!image.width || !image.height || image.width > limits.max_dimension
        || image.height > limits.max_dimension)
        throw std::length_error("source dimensions exceed the pixel limits");
    const auto width = std::size_t(image.width), height = std::size_t(image.height);
    if (width > std::numeric_limits<std::size_t>::max() / height / 4)
        throw std::length_error("source pixel dimensions overflow");
    if (image.pixels.size() != width * height * 4)
        throw std::invalid_argument("source has inconsistent RGBA storage");
    if (image.pixels.capacity() > limits.max_rgba_bytes)
        throw std::length_error("source pixel capacity exceeds its limit");
}
}
struct SurfaceSourceOwner::Data {
    const std::thread::id owner = std::this_thread::get_id();
    std::atomic<std::uint64_t> revision{1};
    bool editing = false;
    SurfaceSourceFormat format = SurfaceSourceFormat::rgba;
    unsigned width = 0, height = 0;
    std::size_t row_bytes = 0, metadata_bytes = 0;
    std::atomic<std::size_t> pixel_bytes{0};
    std::shared_ptr<RgbaImage> rgba;
    std::shared_ptr<OrdinaryMaskImage> gray;
    std::weak_ptr<void> authority;
};
SurfaceSourceOwner::SurfaceSourceOwner(std::unique_ptr<Data> data) noexcept : data_(std::move(data)) {}
SurfaceSourceOwner::~SurfaceSourceOwner() = default;
SurfaceSource SurfaceSourceOwner::from_rgba(RgbaImage image, SurfaceSourceFormat format, ImageLimits limits) {
    if (format != SurfaceSourceFormat::rgbx && format != SurfaceSourceFormat::rgba)
        throw std::invalid_argument("RGBA storage requires an explicit RGBX or RGBA source format");
    validate_rgba_source(image, limits);
    return from_owned_rgba(std::make_shared<RgbaImage>(std::move(image)), format, limits);
}
std::size_t SurfaceSourceOwner::rgba_metadata_bytes() noexcept {
    return sizeof(SurfaceSourceOwner) + sizeof(Data) + sizeof(RgbaImage);
}
SurfaceSource SurfaceSourceOwner::from_owned_rgba(std::shared_ptr<RgbaImage> image,
                                                SurfaceSourceFormat format, ImageLimits limits) {
    if (format != SurfaceSourceFormat::rgbx && format != SurfaceSourceFormat::rgba)
        throw std::invalid_argument("RGBA storage requires an explicit RGBX or RGBA source format");
    if (!image) throw std::invalid_argument("source pixel allocation is null");
    validate_rgba_source(*image, limits);
    if (image->texture_alpha != TextureAlphaRole::coverage
        && (image->texture_alpha != TextureAlphaRole::rgbx_padding || format != SurfaceSourceFormat::rgbx))
        throw std::invalid_argument("texture alpha role differs from its source format");
    auto data = std::make_unique<Data>();
    data->format = format; data->width = image->width; data->height = image->height;
    data->row_bytes = std::size_t(image->width) * 4;
    data->metadata_bytes = rgba_metadata_bytes();
    data->pixel_bytes = image->pixels.capacity();
    // The actual object is mutable from construction. Const aliases do not
    // require casting away const from an already published immutable image.
    seal_immutable_rgba(image);
    data->rgba = std::move(image);
    return SurfaceSource(new SurfaceSourceOwner(std::move(data)));
}
SurfaceSource SurfaceSourceOwner::from_gray(OrdinaryMaskImage image, RenderLimits limits) {
    validate_ordinary_mask_image(image, limits);
    if (image.retained_source_bytes)
        throw std::invalid_argument("cache-backed gray source requires its retained source owner");
    auto data = std::make_unique<Data>();
    data->format = SurfaceSourceFormat::gray8; data->width = image.width; data->height = image.height;
    data->row_bytes = image.width;
    data->metadata_bytes = sizeof(SurfaceSourceOwner) + sizeof(Data) + sizeof(OrdinaryMaskImage)
        + image.requested_resource.capacity() + image.resolved_resource.capacity();
    data->pixel_bytes = image.values.capacity();
    data->gray = std::make_shared<OrdinaryMaskImage>(std::move(image));
    return SurfaceSource(new SurfaceSourceOwner(std::move(data)));
}
const void* SurfaceSourceOwner::identity() const noexcept { return this; }
bool SurfaceSourceOwner::same_owner(const SurfaceSourceOwner& other) const noexcept { return this == &other; }
std::uint64_t SurfaceSourceOwner::revision() const noexcept { return data_->revision.load(std::memory_order_relaxed); }
bool SurfaceSourceOwner::editing() const noexcept { return data_->editing; }
SurfaceSourceFormat SurfaceSourceOwner::format() const noexcept { return data_->format; }
unsigned SurfaceSourceOwner::width() const noexcept { return data_->width; }
unsigned SurfaceSourceOwner::height() const noexcept { return data_->height; }
std::size_t SurfaceSourceOwner::row_bytes() const noexcept { return data_->row_bytes; }
std::size_t SurfaceSourceOwner::pixel_bytes() const noexcept {
    return data_->pixel_bytes.load(std::memory_order_relaxed);
}
const void* SurfaceSourceOwner::pixel_backing_identity() const noexcept {
    return data_->rgba ? static_cast<const void*>(data_->rgba.get()) : static_cast<const void*>(data_->gray.get());
}
std::size_t SurfaceSourceOwner::metadata_bytes() const noexcept { return data_->metadata_bytes; }
void SurfaceSourceOwner::require_owner() const {
    if (data_->owner != std::this_thread::get_id())
        throw std::logic_error("source pixel queries require the serial source owner thread");
    if (data_->editing)
        throw std::logic_error("source pixel queries require completed editing");
}
bool SurfaceSourceOwner::on_owner_thread() const noexcept { return data_->owner == std::this_thread::get_id(); }
bool SurfaceSourceOwner::owns_rgba(const RgbaImage* image) const noexcept { return data_->rgba.get() == image; }
bool SurfaceSourceOwner::belongs_to(const std::shared_ptr<void>& authority) const noexcept {
    return data_->authority.lock() == authority;
}
bool SurfaceSourceOwner::can_bind_to(const std::shared_ptr<void>& authority) const noexcept {
    const auto previous = data_->authority.lock();
    return !previous || previous == authority;
}
void SurfaceSourceOwner::bind_authority(const std::shared_ptr<void>& authority) {
    if (const auto previous = data_->authority.lock(); previous && previous != authority)
        throw std::logic_error("source belongs to another live cache authority");
    data_->authority = authority;
}
void SurfaceSourceOwner::begin_edit() {
    require_owner();
    if (!data_->rgba) throw std::invalid_argument("source editing requires RGBX or RGBA storage");
    if (revision() == std::numeric_limits<std::uint64_t>::max())
        throw std::length_error("source content revision exhausted");
    data_->editing = true;
}
void SurfaceSourceOwner::finish_edit(std::shared_ptr<RgbaImage> pixels, bool changed) noexcept {
    if (changed) {
        // The writable copy may carry the previous immutable image's receipts.
        // Its new revision must hash and compress the pixels it actually publishes.
        pixels->has_immutable_rgba_sha1 = false;
        pixels->immutable_zlib_bytes.reset();
        seal_immutable_rgba(pixels);
        data_->rgba = std::move(pixels);
        data_->pixel_bytes.store(data_->rgba->pixels.capacity(), std::memory_order_relaxed);
        data_->revision.fetch_add(1, std::memory_order_relaxed);
    }
    data_->editing = false;
}
std::shared_ptr<const RgbaImage> SurfaceSourceOwner::rgba_image() const {
    require_owner(); return data_->rgba;
}
std::shared_ptr<const OrdinaryMaskImage> SurfaceSourceOwner::gray_image() const {
    require_owner(); return data_->gray;
}
SurfaceSourceSample SurfaceSourceOwner::sample() const {
    require_owner();
    return {shared_from_this(), revision(), format(), width(), height(), row_bytes(), data_->rgba, data_->gray};
}
} // namespace selenis
