// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "capacity_defaults.hpp"

#include <array>
#include <cstddef>
#include <initializer_list>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

namespace selenis {

struct GpuRgbaBacking {
    virtual ~GpuRgbaBacking() = default;
    virtual bool content_available() const noexcept { return true; }
    virtual void materialize_rgba(std::vector<unsigned char>& destination) const = 0;
};

class RgbaPixels {
public:
    using value_type = unsigned char;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using reference = unsigned char&;
    using const_reference = const unsigned char&;
    using pointer = unsigned char*;
    using const_pointer = const unsigned char*;
    using iterator = std::vector<unsigned char>::iterator;
    using const_iterator = std::vector<unsigned char>::const_iterator;

    RgbaPixels() = default;
    RgbaPixels(std::vector<unsigned char> bytes) noexcept : storage_(std::move(bytes)) {}
    RgbaPixels(std::initializer_list<unsigned char> init) : storage_(init) {}
    explicit RgbaPixels(std::size_t count, unsigned char value = 0) : storage_(count, value) {}
    RgbaPixels(std::shared_ptr<const GpuRgbaBacking> backing, std::size_t byte_size) noexcept
        : backing_(std::move(backing)), unmaterialized_bytes_(byte_size) {}

    bool has_gpu_backing() const noexcept { return static_cast<bool>(backing_); }
    bool content_available() const noexcept {
        return !storage_.empty() || !backing_ || backing_->content_available();
    }
    const std::shared_ptr<const GpuRgbaBacking>& gpu_backing() const noexcept { return backing_; }

    std::size_t size() const noexcept {
        return (!storage_.empty() || !backing_) ? storage_.size() : unmaterialized_bytes_;
    }
    std::size_t capacity() const noexcept {
        return (!storage_.empty() || !backing_) ? storage_.capacity() : unmaterialized_bytes_;
    }
    std::size_t max_size() const noexcept { return storage_.max_size(); }
    bool empty() const noexcept { return size() == 0; }

    void ensure_materialized() const {
        if (backing_ && storage_.empty() && unmaterialized_bytes_) {
            backing_->materialize_rgba(storage_);
        }
    }
    void detach_gpu_backing() noexcept {
        backing_.reset();
        unmaterialized_bytes_ = 0;
    }

    const unsigned char* data() const {
        ensure_materialized();
        return storage_.data();
    }
    unsigned char* data() {
        ensure_materialized();
        detach_gpu_backing();
        return storage_.data();
    }
    const unsigned char& operator[](std::size_t index) const {
        ensure_materialized();
        return storage_[index];
    }
    unsigned char& operator[](std::size_t index) {
        ensure_materialized();
        detach_gpu_backing();
        return storage_[index];
    }
    const unsigned char& at(std::size_t index) const {
        ensure_materialized();
        return storage_.at(index);
    }
    unsigned char& at(std::size_t index) {
        ensure_materialized();
        detach_gpu_backing();
        return storage_.at(index);
    }
    const_iterator begin() const {
        ensure_materialized();
        return storage_.begin();
    }
    const_iterator end() const {
        ensure_materialized();
        return storage_.end();
    }
    iterator begin() {
        ensure_materialized();
        detach_gpu_backing();
        return storage_.begin();
    }
    iterator end() {
        ensure_materialized();
        detach_gpu_backing();
        return storage_.end();
    }
    const unsigned char& front() const {
        ensure_materialized();
        return storage_.front();
    }
    unsigned char& front() {
        ensure_materialized();
        detach_gpu_backing();
        return storage_.front();
    }
    const unsigned char& back() const {
        ensure_materialized();
        return storage_.back();
    }
    unsigned char& back() {
        ensure_materialized();
        detach_gpu_backing();
        return storage_.back();
    }

    void resize(std::size_t count) {
        if (backing_ && storage_.empty() && count != 0) ensure_materialized();
        detach_gpu_backing();
        storage_.resize(count);
    }
    void resize(std::size_t count, unsigned char value) {
        if (backing_ && storage_.empty() && count != 0) ensure_materialized();
        detach_gpu_backing();
        storage_.resize(count, value);
    }
    void reserve(std::size_t count) {
        if (backing_ && storage_.empty()) ensure_materialized();
        storage_.reserve(count);
    }
    void clear() noexcept {
        detach_gpu_backing();
        storage_.clear();
    }
    void push_back(unsigned char value) {
        ensure_materialized();
        detach_gpu_backing();
        storage_.push_back(value);
    }
    void pop_back() {
        ensure_materialized();
        detach_gpu_backing();
        storage_.pop_back();
    }
    template<class InputIt>
    iterator insert(const_iterator pos, InputIt first, InputIt last) {
        ensure_materialized();
        detach_gpu_backing();
        return storage_.insert(pos, first, last);
    }
    template<class InputIt>
    void assign(InputIt first, InputIt last) {
        detach_gpu_backing();
        storage_.assign(first, last);
    }
    void assign(std::initializer_list<unsigned char> init) {
        detach_gpu_backing();
        storage_.assign(init);
    }
    void swap(RgbaPixels& other) noexcept {
        storage_.swap(other.storage_);
        backing_.swap(other.backing_);
        std::swap(unmaterialized_bytes_, other.unmaterialized_bytes_);
    }
    void swap(std::vector<unsigned char>& other) {
        ensure_materialized();
        detach_gpu_backing();
        storage_.swap(other);
    }

    const std::vector<unsigned char>& vector() const {
        ensure_materialized();
        return storage_;
    }
    std::vector<unsigned char>& vector() {
        ensure_materialized();
        detach_gpu_backing();
        return storage_;
    }
    operator const std::vector<unsigned char>&() const & { return vector(); }
    operator std::vector<unsigned char>&() & { return vector(); }
    operator std::vector<unsigned char>&&() && {
        ensure_materialized();
        detach_gpu_backing();
        return std::move(storage_);
    }

    friend bool operator==(const RgbaPixels& a, const RgbaPixels& b) {
        if (a.size() != b.size()) return false;
        return a.vector() == b.vector();
    }
    friend bool operator!=(const RgbaPixels& a, const RgbaPixels& b) { return !(a == b); }
    friend bool operator==(const RgbaPixels& a, const std::vector<unsigned char>& b) {
        if (a.size() != b.size()) return false;
        return a.vector() == b;
    }
    friend bool operator!=(const RgbaPixels& a, const std::vector<unsigned char>& b) { return !(a == b); }
    friend bool operator==(const std::vector<unsigned char>& a, const RgbaPixels& b) { return b == a; }
    friend bool operator!=(const std::vector<unsigned char>& a, const RgbaPixels& b) { return !(b == a); }

private:
    mutable std::vector<unsigned char> storage_;
    mutable std::shared_ptr<const GpuRgbaBacking> backing_;
    mutable std::size_t unmaterialized_bytes_ = 0;
};

// The source producer selects how a texture sampler consumes byte3.
// Software RGBX output retains padding; GPU raw1 retains sampled alpha.
enum class TextureAlphaRole { coverage, rgbx_padding };
struct RgbaImage {
    unsigned width = 0, height = 0;
    RgbaPixels pixels;
    // Encoded-source fact recorded by the validated built-in PNG decoder.
    // Pixels remain RGBA8; equal RGB/opaque alpha cannot establish this flag.
    // It restricts ordinary mask foreground admission, not native GPU storage.
    bool opaque_gray8_source = false;
    TextureAlphaRole texture_alpha = TextureAlphaRole::coverage;
    // Control-block identity recorded when an engine producer publishes an
    // immutable shared RgbaImage. Bare mutable test allocations leave this empty.
    mutable std::weak_ptr<const RgbaImage> immutable_self{};
    mutable bool has_immutable_rgba_sha1 = false;
    mutable std::array<char, 40> immutable_rgba_sha1{};
    mutable std::shared_ptr<const std::string> immutable_zlib_bytes{};
};

inline std::shared_ptr<const RgbaImage> seal_immutable_rgba(std::shared_ptr<const RgbaImage> image) noexcept {
    if (image) image->immutable_self = image;
    return image;
}
inline const std::shared_ptr<RgbaImage>& seal_immutable_rgba(const std::shared_ptr<RgbaImage>& image) noexcept {
    if (image) image->immutable_self = image;
    return image;
}

// Borrowed RGBA8 rows. The caller keeps the storage alive for the operation;
// kernels may edit width * 4 bytes in each row, but do not resize the allocation
// or write row padding. Source format is supplied separately by its producer.
struct MutableRgbaPixels {
    unsigned char* data = nullptr;
    std::size_t size = 0, row_bytes = 0;
    unsigned width = 0, height = 0;
};

struct ImageLimits {
    std::size_t max_file_bytes = capacity::script_bytes;
    unsigned max_dimension = 8192;
    std::size_t max_rgba_bytes = 64 * 1024 * 1024;
    std::size_t max_chunks = 4096;
    // Independent ceilings for compressed and inflated ICC profile bytes.
    std::size_t max_icc_bytes = 1024 * 1024;
    // Optional conservative preparation ceiling, including the encoded input
    // and simultaneous decoder/output buffers. Zero retains ordinary decoding
    // limits. Explicit preparation ceilings currently support PNG only.
    std::size_t max_preparation_bytes = 0;
};

enum class ImagePixelOperation { negative, gray, sepia, add, multiply };
// Literal source-row operations from the supported Android ARM64 Rev3294
// four-byte source branch. Color is already decoded into storage-byte order.
// Add saturates all four bytes; the other operations preserve byte3. Blend
// uses the independently typed software surface kernel. Preflight precedes
// writes, and the valid row loop allocates no memory or changes row padding.
void edit_rgba_rows(MutableRgbaPixels pixels, ImagePixelOperation operation,
                    std::array<unsigned char, 4> color = {}, ImageLimits limits = {});

RgbaImage decode_png_rgba(std::string_view bytes, ImageLimits limits = {});

} // namespace selenis
