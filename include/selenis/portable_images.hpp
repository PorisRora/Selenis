// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "images.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {
using PortableImageId = std::uint64_t;
enum class PortableImageSource : std::uint8_t { rgba = 0, resource = 1 };
// Pointer-free archive values. Resource pixels are rebuilt and checked against
// the captured four-byte pixel identity plus explicit source facts. Generated
// images own bounded bytes; v1 implicitly uses coverage and has no gray fact.
struct PortableImage {
    PortableImageId id = 0;
    PortableImageSource source = PortableImageSource::rgba;
    std::string resource;
    unsigned width = 0, height = 0;
    std::string rgba_sha1;
    std::vector<unsigned char> pixels;
    TextureAlphaRole texture_alpha = TextureAlphaRole::coverage;
    bool opaque_gray8_source = false; // Actual decoder/source fact, never inferred from pixels.
    mutable std::array<char, 40> cached_zlib_sha1{};
    mutable std::shared_ptr<const std::string> cached_zlib_bytes{};
    mutable std::weak_ptr<const RgbaImage> source_owner{};
};
struct PortableImages {
    static constexpr std::uint32_t current_version = 3;
    std::uint32_t version = 1; // Ordinary coverage-only captures retain the original wire.
    std::vector<PortableImage> images;
};
struct PortableImageLimits {
    static constexpr std::size_t maximum_images = 4096;
    static constexpr std::size_t maximum_rgba_bytes = 128 * 1024 * 1024;
    static constexpr std::size_t maximum_metadata_bytes = 8 * 1024 * 1024;
    static constexpr std::size_t maximum_resource_bytes = 4096;
    static constexpr unsigned maximum_dimension = 8192;
    std::size_t max_images = maximum_images;
    std::size_t max_rgba_bytes = maximum_rgba_bytes;
    std::size_t max_metadata_bytes = maximum_metadata_bytes;
    unsigned max_dimension = maximum_dimension;
    std::size_t max_resource_bytes = 1024;
};
struct PortableImageProvenance {
    PortableImageSource source = PortableImageSource::rgba;
    std::string resource; // Explicit mounted key; never inferred from a pointer.
};
class PortableImageBindings;
// Process-local capture context shared by Scene and Text. It keeps source image
// owners alive solely to prevent identity reuse while capturing several domains.
// Neither those owners nor the identity map are archive values. Every add has a
// strong guarantee; a whole-domain capture stages a copy and swaps on success.
class PortableImageCapture final {
public:
    explicit PortableImageCapture(PortableImageLimits limits = {});
    ~PortableImageCapture();
    PortableImageCapture(const PortableImageCapture&);
    PortableImageCapture& operator=(const PortableImageCapture&);
    PortableImageCapture(PortableImageCapture&&) noexcept;
    PortableImageCapture& operator=(PortableImageCapture&&) noexcept;
    PortableImageId add(std::shared_ptr<const RgbaImage> image,
                        PortableImageProvenance provenance = {});
    const PortableImages& images() const noexcept;
    PortableImages snapshot() const;
    // Captured process-local owners for pure cross-domain validation, without IO.
    // This is not a restored owner table and is never part of the archive.
    PortableImageBindings bindings() const;
    PortableImageLimits limits() const noexcept;
    void swap(PortableImageCapture& other) noexcept;
    class RollbackGuard final {
    public:
        explicit RollbackGuard(PortableImageCapture& target) noexcept;
        ~RollbackGuard();
        RollbackGuard(const RollbackGuard&) = delete;
        RollbackGuard& operator=(const RollbackGuard&) = delete;
        void commit() noexcept { target_ = nullptr; }
    private:
        PortableImageCapture* target_ = nullptr;
        std::size_t size_ = 0;
        std::uint32_t version_ = 1;
        std::size_t retained_capacity_ = 0;
        std::size_t logical_pixels_ = 0;
        std::size_t metadata_bytes_ = 0;
        std::size_t inline_pixels_ = 0;
    };
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
using PortableImageReader = std::function<RgbaImage(std::string_view mounted_key)>;
// Rebuilt immutable owners are process-local and shared by every archive ID use.
// No IO occurs when a Scene or Text later asks this table for an image.
class PortableImageBindings final {
public:
    const std::shared_ptr<const RgbaImage>& at(PortableImageId id) const;
    bool contains(PortableImageId id) const noexcept;
    std::size_t size() const noexcept;
    std::size_t pixel_bytes() const noexcept;
    // Declared binding-map footprint; pixels and caller-owned source preparation
    // are separate charges. This is not an allocator/RSS measurement.
    std::size_t metadata_bytes() const noexcept;
    // Restore-only alias reconnection. It must preserve the admitted archive
    // identity, including alpha role and the actual rebuilt gray-source fact;
    // no resource IO or pixel copy is performed.
    // The caller admits simultaneous old/new source storage before calling.
    void rebind(PortableImageId id, std::shared_ptr<const RgbaImage> image);
private:
    friend class PortableImageCapture;
    friend PortableImageBindings prepare_portable_images(
        const PortableImages&, PortableImageReader, PortableImageLimits);
    struct Binding {
        std::shared_ptr<const RgbaImage> image;
        unsigned width = 0, height = 0;
        std::array<char, 40> rgba_sha1{};
        TextureAlphaRole texture_alpha = TextureAlphaRole::coverage;
        bool opaque_gray8_source = false;
        std::size_t capacity = 0;
    };
    static std::size_t declared_metadata_bytes(std::size_t count) noexcept;
    void insert(PortableImageId id, std::shared_ptr<const RgbaImage> image,
                const PortableImage& identity);
    std::map<PortableImageId, Binding> images_;
    PortableImageLimits limits_;
    std::size_t pixel_bytes_ = 0;
};
// Validates IDs, dimensions, every source descriptor, content identity, and the
// global table budget before rebuilding any image. Failure publishes no table.
PortableImageBindings prepare_portable_images(const PortableImages& images,
    PortableImageReader reader = {}, PortableImageLimits limits = {});
// Upper bound using raw pixels and any metadata needed by a v3 encoding.
std::size_t portable_image_payload_bytes(const PortableImages& images,
    PortableImageLimits limits = {});
// Original little-endian value codec, separate from native FlatMemory envelopes.
// The outer slot container supplies its own domain/version/integrity framing.
std::string encode_portable_images(const PortableImages& images,
    PortableImageLimits limits = {});
PortableImages decode_portable_images(std::string_view payload,
    PortableImageLimits limits = {});
void prehash_portable_images(const std::vector<const RgbaImage*>& images);
} // namespace selenis
