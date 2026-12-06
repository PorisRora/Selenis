// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/portable_images.hpp"
#include "selenis/resources.hpp"
#include "lodepng.h"
#include "sha1.hpp"
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <set>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

namespace selenis {
namespace {
constexpr std::size_t image_record_bytes = 69;
void alpha_role(TextureAlphaRole role, std::uint32_t version, bool gray_source = false) {
    if (role != TextureAlphaRole::coverage && role != TextureAlphaRole::rgbx_padding)
        throw std::invalid_argument("unknown portable image alpha role");
    if (version == 1 && (role != TextureAlphaRole::coverage || gray_source))
        throw std::invalid_argument("portable image v1 cannot retain source metadata");
}
void validate_limits(PortableImageLimits limits) {
    if (!limits.max_images || limits.max_images > PortableImageLimits::maximum_images
        || !limits.max_rgba_bytes || limits.max_rgba_bytes > PortableImageLimits::maximum_rgba_bytes
        || !limits.max_metadata_bytes || limits.max_metadata_bytes > PortableImageLimits::maximum_metadata_bytes
        || !limits.max_dimension || limits.max_dimension > PortableImageLimits::maximum_dimension
        || !limits.max_resource_bytes || limits.max_resource_bytes > PortableImageLimits::maximum_resource_bytes)
        throw std::invalid_argument("invalid portable image limits");
}
void charge(std::size_t& total, std::size_t count, std::size_t limit, const char* message) {
    if (count > limit - total) throw std::length_error(message);
    total += count;
}
std::size_t rgba_bytes(unsigned width, unsigned height, PortableImageLimits limits) {
    if (!width || !height || width > limits.max_dimension || height > limits.max_dimension
        || std::size_t(width) > limits.max_rgba_bytes / height / 4)
        throw std::length_error("portable image dimensions exceed the RGBA budget");
    return std::size_t(width) * height * 4;
}
std::string rgba_hash(std::string_view bytes) {
    uint32_t digest[5];
    std::string buffer;
    uint64_t transforms = 0;
    reset(digest, buffer, transforms);
    const auto* raw = reinterpret_cast<const unsigned char*>(bytes.data());
    std::size_t offset = 0;
    while (bytes.size() - offset >= BLOCK_BYTES) {
        uint32_t block[BLOCK_INTS];
        for (std::size_t i = 0; i < BLOCK_INTS; ++i) {
            const auto* p = raw + offset + 4 * i;
            block[i] = static_cast<uint32_t>(p[3])
                     | (static_cast<uint32_t>(p[2]) << 8)
                     | (static_cast<uint32_t>(p[1]) << 16)
                     | (static_cast<uint32_t>(p[0]) << 24);
        }
        transform(digest, block, transforms);
        offset += BLOCK_BYTES;
    }
    buffer.assign(bytes.data() + offset, bytes.size() - offset);
    const uint64_t total_bits = (transforms * BLOCK_BYTES + buffer.size()) * 8;
    buffer += static_cast<char>(0x80);
    const std::size_t orig_size = buffer.size();
    while (buffer.size() < BLOCK_BYTES) buffer += static_cast<char>(0x00);
    uint32_t block[BLOCK_INTS];
    buffer_to_block(buffer, block);
    if (orig_size > BLOCK_BYTES - 8) {
        transform(digest, block, transforms);
        for (std::size_t i = 0; i < BLOCK_INTS - 2; ++i) block[i] = 0;
    }
    block[BLOCK_INTS - 1] = static_cast<uint32_t>(total_bits);
    block[BLOCK_INTS - 2] = static_cast<uint32_t>(total_bits >> 32);
    transform(digest, block, transforms);
    static constexpr char hex_digits[] = "0123456789abcdef";
    std::string result(40, '0');
    for (std::size_t i = 0; i < 5; ++i) {
        for (unsigned j = 0; j < 8; ++j)
            result[i * 8 + j] = hex_digits[(digest[i] >> ((7 - j) * 4)) & 0x0fu];
    }
    return result; // Content identity, not authentication.
}
std::string_view pixel_view(const std::vector<unsigned char>& pixels) {
    return {reinterpret_cast<const char*>(pixels.data()), pixels.size()};
}
std::string image_rgba_hash(const RgbaImage& image) {
    const auto view = pixel_view(image.pixels);
    const auto locked = image.immutable_self.lock();
    if (locked.get() == &image) {
        if (!image.has_immutable_rgba_sha1) {
            const auto computed = rgba_hash(view);
            std::memcpy(image.immutable_rgba_sha1.data(), computed.data(), 40);
            image.has_immutable_rgba_sha1 = true;
            return computed;
        }
        return std::string(image.immutable_rgba_sha1.data(), 40);
    }
    return rgba_hash(view);
}
bool has_cached_zlib(const PortableImage& image) noexcept {
    return image.cached_zlib_bytes
        && image.rgba_sha1.size() == 40
        && std::memcmp(image.cached_zlib_sha1.data(), image.rgba_sha1.data(), 40) == 0;
}
void provenance(PortableImageSource source, std::string_view key, PortableImageLimits limits) {
    if (source == PortableImageSource::rgba) {
        if (!key.empty()) throw std::invalid_argument("endogenous portable image cannot declare a resource key");
    } else if (source == PortableImageSource::resource) {
        if (key.empty() || key.size() > limits.max_resource_bytes || resource_key(key) != key)
            throw std::invalid_argument("portable image resource must be a bounded canonical mounted key");
    } else throw std::invalid_argument("unknown portable image source");
}
struct ImageView {
    PortableImageId id;
    PortableImageSource source;
    std::string_view resource;
    unsigned width, height;
    std::string_view hash, pixels;
    TextureAlphaRole texture_alpha = TextureAlphaRole::coverage;
    bool opaque_gray8_source = false;
};
struct ImageBudget {
    explicit ImageBudget(PortableImageLimits requested) : limits(requested) { validate_limits(limits); }
    PortableImageLimits limits;
    std::size_t pixels = 0, metadata = 0, inline_pixels = 0;
    std::set<PortableImageId> ids;
    std::uint32_t version = 1;
    void header(std::uint32_t input_version, std::size_t count) {
        if (!input_version || input_version > PortableImages::current_version)
            throw std::invalid_argument("unsupported portable image version");
        version = input_version;
        if (count > limits.max_images) throw std::length_error("portable image count budget exceeded");
        charge(metadata, 8, limits.max_metadata_bytes, "portable image metadata budget exceeded");
    }
    void add(const ImageView& image, const std::string* precomputed_hash = nullptr) {
        if (!image.id || !ids.insert(image.id).second)
            throw std::invalid_argument("zero or duplicate portable image archive ID");
        provenance(image.source, image.resource, limits);
        alpha_role(image.texture_alpha, version, image.opaque_gray8_source);
        const auto bytes = rgba_bytes(image.width, image.height, limits);
        charge(pixels, bytes, limits.max_rgba_bytes, "portable image global RGBA budget exceeded");
        charge(metadata, image_record_bytes + (version >= 2 ? 1 : 0) + (version >= 3 ? 1 : 0),
               limits.max_metadata_bytes, "portable image metadata budget exceeded");
        charge(metadata, image.resource.size(), limits.max_metadata_bytes, "portable image metadata budget exceeded");
        if (image.hash.size() != 40 || image.hash.find_first_not_of("0123456789abcdef") != std::string_view::npos)
            throw std::invalid_argument("invalid portable image RGBA identity");
        if (image.source == PortableImageSource::rgba) {
            if (image.pixels.size() != bytes
                || (precomputed_hash ? *precomputed_hash : rgba_hash(image.pixels)) != image.hash)
                throw std::invalid_argument("portable endogenous image bytes or identity differ");
            inline_pixels += bytes; // Already admitted by the global pixel budget.
        } else if (!image.pixels.empty())
            throw std::invalid_argument("portable resource image cannot also contain endogenous pixels");
    }
};
ImageView view(const PortableImage& image) {
    return {image.id, image.source, image.resource, image.width, image.height,
            image.rgba_sha1, pixel_view(image.pixels), image.texture_alpha, image.opaque_gray8_source};
}
ImageBudget validate_images(const PortableImages& images, PortableImageLimits limits) {
    ImageBudget budget(limits); budget.header(images.version, images.images.size());
    std::size_t total_inline = 0;
    std::vector<std::size_t> hash_indices;
    for (std::size_t i = 0; i < images.images.size(); ++i) {
        const auto& img = images.images[i];
        if (img.source == PortableImageSource::rgba && !img.pixels.empty()) {
            total_inline += img.pixels.size();
            hash_indices.push_back(i);
        }
    }
    if (hash_indices.size() <= 1 || total_inline < 256 * 1024) {
        for (const auto& image : images.images) {
            budget.add(view(image));
        }
        return budget;
    }
    std::sort(hash_indices.begin(), hash_indices.end(), [&](std::size_t a, std::size_t b) {
        return images.images[a].pixels.size() > images.images[b].pixels.size();
    });
    std::vector<std::string> hashes(images.images.size());
    const auto hw = std::max<unsigned>(2u, std::min<unsigned>(16u, std::thread::hardware_concurrency()));
    const auto worker_count = std::min<std::size_t>(hash_indices.size(), hw);
    std::atomic<std::size_t> cursor{0};
    std::vector<std::exception_ptr> errors(worker_count);
    std::vector<std::thread> workers;
    workers.reserve(worker_count);
    for (std::size_t w = 0; w < worker_count; ++w) {
        workers.emplace_back([&, w]() {
            try {
                for (;;) {
                    const auto pos = cursor.fetch_add(1, std::memory_order_relaxed);
                    if (pos >= hash_indices.size()) break;
                    const auto idx = hash_indices[pos];
                    hashes[idx] = rgba_hash(pixel_view(images.images[idx].pixels));
                }
            } catch (...) {
                errors[w] = std::current_exception();
            }
        });
    }
    for (auto& worker : workers) worker.join();
    for (const auto& error : errors) if (error) std::rethrow_exception(error);
    for (std::size_t i = 0; i < images.images.size(); ++i) {
        const auto& image = images.images[i];
        const std::string* precomputed = !hashes[i].empty() ? &hashes[i] : nullptr;
        budget.add(view(image), precomputed);
    }
    return budget;
}
class ImageReader {
public:
    explicit ImageReader(std::string_view bytes) : bytes_(bytes) {}
    std::uint64_t number(unsigned count) {
        const auto bytes = take(count); std::uint64_t value = 0;
        for (unsigned i = 0; i < count; ++i) value |= std::uint64_t(static_cast<unsigned char>(bytes[i])) << (8 * i);
        return value;
    }
    std::string_view take(std::uint64_t count) {
        if (count > bytes_.size() - offset_) throw std::invalid_argument("truncated portable image payload");
        const auto result = bytes_.substr(offset_, static_cast<std::size_t>(count));
        offset_ += static_cast<std::size_t>(count); return result;
    }
    bool empty() const noexcept { return offset_ == bytes_.size(); }
private:
    std::string_view bytes_; std::size_t offset_ = 0;
};
void write_number(std::string& bytes, std::uint64_t value, unsigned count) {
    for (unsigned i = 0; i < count; ++i) bytes.push_back(static_cast<char>(value >> (8 * i)));
}
std::string zlib_compress(std::string_view input) {
    auto settings = lodepng_default_compress_settings;
    settings.windowsize = 128;
    settings.nicematch = 16;
    settings.lazymatching = 0;
    unsigned char* output = nullptr;
    std::size_t size = 0;
    const auto error = lodepng_zlib_compress(&output, &size,
        reinterpret_cast<const unsigned char*>(input.data()), input.size(), &settings);
    const std::unique_ptr<unsigned char, decltype(&std::free)> owner(output, &std::free);
    if (error == 83) throw std::bad_alloc();
    if (error) throw std::runtime_error(std::string("portable image zlib compression failed: ") + lodepng_error_text(error));
    return std::string(reinterpret_cast<const char*>(output), size);
}
std::vector<unsigned char> zlib_decompress_bytes(std::string_view input, std::size_t expected) {
    if (input.size() < 6) throw std::invalid_argument("truncated portable image zlib stream");
    auto settings = lodepng_default_decompress_settings;
    settings.max_output_size = expected;
    unsigned char* output = nullptr;
    std::size_t size = 0;
    const auto error = lodepng_zlib_decompress(&output, &size,
        reinterpret_cast<const unsigned char*>(input.data()), input.size(), &settings);
    const std::unique_ptr<unsigned char, decltype(&std::free)> owner(output, &std::free);
    if (error == 83) throw std::bad_alloc();
    if (error) throw std::invalid_argument(std::string("invalid or truncated portable image zlib stream: ") + lodepng_error_text(error));
    if (size != expected) throw std::invalid_argument("portable image zlib output size differs from declared dimensions");
    return std::vector<unsigned char>(output, output + size);
}
}

struct PortableImageCapture::Impl {
    struct Retained { PortableImageId id; std::shared_ptr<const RgbaImage> owner; std::size_t capacity; };
    PortableImageLimits limits;
    PortableImages values;
    std::map<const RgbaImage*, Retained> identities;
    std::size_t retained_capacity = 0;
    std::size_t logical_pixels = 0, metadata_bytes = 0, inline_pixels = 0;
    explicit Impl(PortableImageLimits requested) : limits(requested) {
        ImageBudget budget(limits); budget.header(values.version,0);
        metadata_bytes = budget.metadata;
    }
};
PortableImageCapture::PortableImageCapture(PortableImageLimits limits) : impl_(std::make_unique<Impl>(limits)) {}
PortableImageCapture::~PortableImageCapture() = default;
PortableImageCapture::PortableImageCapture(const PortableImageCapture& source)
    : impl_(source.impl_ ? std::make_unique<Impl>(*source.impl_) : std::make_unique<Impl>(PortableImageLimits{})) {}
PortableImageCapture& PortableImageCapture::operator=(const PortableImageCapture& source) {
    if (this != &source) { PortableImageCapture staged(source); swap(staged); }
    return *this;
}
PortableImageCapture::PortableImageCapture(PortableImageCapture&&) noexcept = default;
PortableImageCapture& PortableImageCapture::operator=(PortableImageCapture&&) noexcept = default;
void PortableImageCapture::swap(PortableImageCapture& other) noexcept { impl_.swap(other.impl_); }
PortableImageCapture::RollbackGuard::RollbackGuard(PortableImageCapture& target) noexcept
    : target_(target.impl_ ? &target : nullptr) {
    if (target_) {
        const auto& impl = *target_->impl_;
        size_ = impl.values.images.size();
        version_ = impl.values.version;
        retained_capacity_ = impl.retained_capacity;
        logical_pixels_ = impl.logical_pixels;
        metadata_bytes_ = impl.metadata_bytes;
        inline_pixels_ = impl.inline_pixels;
    }
}
PortableImageCapture::RollbackGuard::~RollbackGuard() {
    if (!target_ || !target_->impl_) return;
    auto& impl = *target_->impl_;
    impl.values.images.resize(size_);
    for (auto it = impl.identities.begin(); it != impl.identities.end();) {
        if (it->second.id > size_) it = impl.identities.erase(it);
        else ++it;
    }
    impl.values.version = version_;
    impl.retained_capacity = retained_capacity_;
    impl.logical_pixels = logical_pixels_;
    impl.metadata_bytes = metadata_bytes_;
    impl.inline_pixels = inline_pixels_;
}
void prehash_portable_images(const std::vector<const RgbaImage*>& images) {
    std::vector<const RgbaImage*> work;
    work.reserve(images.size());
    std::set<const RgbaImage*> seen;
    std::size_t total_bytes = 0;
    for (const auto* img : images) {
        if (!img || img->pixels.empty() || img->has_immutable_rgba_sha1) continue;
        if (img->immutable_self.lock().get() != img) continue;
        if (seen.insert(img).second) {
            img->pixels.ensure_materialized();
            work.push_back(img);
            total_bytes += img->pixels.size();
        }
    }
    if (work.empty()) return;
    if (work.size() == 1 || total_bytes < 256 * 1024) {
        for (const auto* img : work) (void)image_rgba_hash(*img);
        return;
    }
    std::sort(work.begin(), work.end(), [](const RgbaImage* a, const RgbaImage* b) {
        return a->pixels.size() > b->pixels.size();
    });
    const auto hw = std::max<unsigned>(2u, std::min<unsigned>(16u, std::thread::hardware_concurrency()));
    const auto worker_count = std::min<std::size_t>(work.size(), hw);
    std::atomic<std::size_t> cursor{0};
    std::vector<std::thread> workers;
    workers.reserve(worker_count);
    for (std::size_t w = 0; w < worker_count; ++w) {
        workers.emplace_back([&]() {
            for (;;) {
                const auto pos = cursor.fetch_add(1, std::memory_order_relaxed);
                if (pos >= work.size()) break;
                try {
                    (void)image_rgba_hash(*work[pos]);
                } catch (...) {
                }
            }
        });
    }
    for (auto& worker : workers) worker.join();
}
const PortableImages& PortableImageCapture::images() const noexcept {
    static const PortableImages empty;
    return impl_ ? impl_->values : empty;
}
PortableImages PortableImageCapture::snapshot() const { return images(); }
PortableImageBindings PortableImageCapture::bindings() const {
    PortableImageBindings result;
    if (!impl_) return result;
    result.limits_ = impl_->limits;
    if (PortableImageBindings::declared_metadata_bytes(impl_->identities.size()) > impl_->limits.max_metadata_bytes)
        throw std::length_error("portable image bindings metadata budget exceeded");
    for (const auto& entry : impl_->identities) {
        const auto& image = *entry.second.owner;
        const auto& value = impl_->values.images.at(static_cast<std::size_t>(entry.second.id - 1));
        if (image.texture_alpha != value.texture_alpha
            || image.opaque_gray8_source != value.opaque_gray8_source
            || image.width != value.width || image.height != value.height
            || image.pixels.size() != rgba_bytes(image.width, image.height, impl_->limits)
            || image.pixels.capacity() != entry.second.capacity
            || image_rgba_hash(image) != value.rgba_sha1)
            throw std::invalid_argument("shared portable image changed before capture validation");
        result.insert(entry.second.id, entry.second.owner, value);
    }
    return result;
}
PortableImageLimits PortableImageCapture::limits() const noexcept { return impl_ ? impl_->limits : PortableImageLimits{}; }
PortableImageId PortableImageCapture::add(std::shared_ptr<const RgbaImage> image,
                                         PortableImageProvenance origin) {
    if (!impl_ || !image) throw std::invalid_argument("portable image capture requires an active context and owned image");
    alpha_role(image->texture_alpha, PortableImages::current_version);
    provenance(origin.source, origin.resource, impl_->limits);
    const auto count = rgba_bytes(image->width, image->height, impl_->limits);
    if (image->pixels.size() != count) throw std::invalid_argument("inconsistent captured portable RGBA image");
    const auto hash = image_rgba_hash(*image);
    const auto found = impl_->identities.find(image.get());
    if (found != impl_->identities.end()) {
        const auto& old = impl_->values.images.at(static_cast<std::size_t>(found->second.id - 1));
        if (old.width != image->width || old.height != image->height || old.rgba_sha1 != hash
            || old.texture_alpha != image->texture_alpha || old.opaque_gray8_source != image->opaque_gray8_source)
            throw std::invalid_argument("shared portable image changed during capture");
        if (image->pixels.capacity() != found->second.capacity)
            throw std::invalid_argument("shared portable image owner capacity changed during capture");
        if (origin.source == PortableImageSource::resource && old.source == PortableImageSource::resource
            && old.resource != origin.resource)
            throw std::invalid_argument("shared portable image has inconsistent resource provenance");
        return old.id; // First capture selects a valid source; aliases never duplicate pixels.
    }
    if (impl_->values.images.size() == impl_->limits.max_images)
        throw std::length_error("portable image count budget exceeded");
    auto retained_capacity = impl_->retained_capacity;
    charge(retained_capacity, image->pixels.capacity(), impl_->limits.max_rgba_bytes,
           "portable capture source-owner capacity budget exceeded");
    PortableImage value;
    value.id = impl_->values.images.size() + 1; value.source = origin.source;
    value.resource = std::move(origin.resource); value.width = image->width; value.height = image->height;
    value.rgba_sha1 = hash; value.texture_alpha = image->texture_alpha;
    value.opaque_gray8_source = image->opaque_gray8_source;
    if (value.source == PortableImageSource::rgba) value.pixels = image->pixels;
    if (image->immutable_self.lock().get() == image.get()) {
        value.source_owner = image;
        if (image->immutable_zlib_bytes && value.rgba_sha1.size() == 40) {
            value.cached_zlib_bytes = image->immutable_zlib_bytes;
            std::memcpy(value.cached_zlib_sha1.data(), value.rgba_sha1.data(), 40);
        }
    }
    ImageBudget budget(impl_->limits);
    budget.pixels = impl_->logical_pixels; budget.metadata = impl_->metadata_bytes; budget.inline_pixels = impl_->inline_pixels;
    budget.version = value.texture_alpha == TextureAlphaRole::rgbx_padding || value.opaque_gray8_source
        ? 2 : impl_->values.version;
    if (budget.version != impl_->values.version)
        charge(budget.metadata, impl_->values.images.size(), impl_->limits.max_metadata_bytes,
               "portable image alpha-role metadata budget exceeded");
    budget.add(view(value), &value.rgba_sha1);
    const auto id = value.id;
    const auto* identity = image.get();
    // Allocate the map node before vector publication. A vector allocation
    // failure erases that one provisional map node without touching old values.
    // PortableImage moves cannot throw, including during vector reallocation.
    static_assert(std::is_nothrow_move_constructible_v<PortableImage>);
    const auto inserted = impl_->identities.emplace(identity, Impl::Retained{id,image,image->pixels.capacity()});
    try { impl_->values.images.push_back(std::move(value)); }
    catch (...) { impl_->identities.erase(inserted.first); throw; }
    impl_->values.version = budget.version;
    impl_->retained_capacity = retained_capacity;
    impl_->logical_pixels = budget.pixels; impl_->metadata_bytes = budget.metadata; impl_->inline_pixels = budget.inline_pixels;
    return id;
}
const std::shared_ptr<const RgbaImage>& PortableImageBindings::at(PortableImageId id) const {
    const auto found = images_.find(id);
    if (found == images_.end()) throw std::invalid_argument("missing portable image archive binding");
    return found->second.image;
}
std::size_t PortableImageBindings::declared_metadata_bytes(std::size_t count) noexcept {
    // Bounded catalog, fixed content identities, and conservative map links.
    // Pixel objects/backing and the caller's preparation peak are separate.
    constexpr auto raw_node = sizeof(decltype(images_)::value_type) + 4 * sizeof(void*);
    constexpr auto alignment = alignof(std::max_align_t);
    constexpr auto node = (raw_node + alignment - 1) / alignment * alignment;
    return sizeof(PortableImageBindings) + count * node;
}
std::size_t PortableImageBindings::metadata_bytes() const noexcept {
    return declared_metadata_bytes(images_.size());
}
void PortableImageBindings::insert(PortableImageId id, std::shared_ptr<const RgbaImage> image,
                                  const PortableImage& identity) {
    if (!image || !id || images_.count(id) || identity.rgba_sha1.size() != 40)
        throw std::invalid_argument("invalid portable image binding insertion");
    if (images_.size() == limits_.max_images
        || declared_metadata_bytes(images_.size() + 1) > limits_.max_metadata_bytes)
        throw std::length_error("portable image bindings metadata budget exceeded");
    auto total = pixel_bytes_;
    charge(total, image->pixels.capacity(), limits_.max_rgba_bytes,
           "portable image binding capacity budget exceeded");
    Binding binding;
    binding.width = identity.width; binding.height = identity.height;
    std::copy(identity.rgba_sha1.begin(), identity.rgba_sha1.end(), binding.rgba_sha1.begin());
    binding.texture_alpha = identity.texture_alpha;
    // Legacy resource archives did not encode the gray-source fact. Preserve
    // the rebuilt provider fact for later alias reconnection instead of guessing.
    binding.opaque_gray8_source = image->opaque_gray8_source;
    binding.capacity = image->pixels.capacity(); binding.image = std::move(image);
    images_.emplace(id, std::move(binding)); pixel_bytes_ = total;
}
void PortableImageBindings::rebind(PortableImageId id, std::shared_ptr<const RgbaImage> image) {
    const auto found = images_.find(id);
    if (found == images_.end() || !image)
        throw std::invalid_argument("portable image rebind requires an existing ID and owner");
    auto& binding = found->second;
    if (image->width != binding.width || image->height != binding.height
        || image->texture_alpha != binding.texture_alpha
        || image->opaque_gray8_source != binding.opaque_gray8_source
        || image->pixels.size() != rgba_bytes(binding.width, binding.height, limits_))
        throw std::invalid_argument("portable image rebind differs from admitted source identity");
    const auto hash = image_rgba_hash(*image);
    if (!std::equal(hash.begin(), hash.end(), binding.rgba_sha1.begin()))
        throw std::invalid_argument("portable image rebind differs from admitted pixel identity");
    auto total = pixel_bytes_ - binding.capacity;
    charge(total, image->pixels.capacity(), limits_.max_rgba_bytes,
           "portable image rebind capacity budget exceeded");
    // All checks precede publication. No map/string allocation and no image copy.
    binding.capacity = image->pixels.capacity(); binding.image = std::move(image);
    pixel_bytes_ = total;
}
bool PortableImageBindings::contains(PortableImageId id) const noexcept { return images_.find(id) != images_.end(); }
std::size_t PortableImageBindings::size() const noexcept { return images_.size(); }
std::size_t PortableImageBindings::pixel_bytes() const noexcept { return pixel_bytes_; }
PortableImageBindings prepare_portable_images(const PortableImages& images,
    PortableImageReader reader, PortableImageLimits limits) {
    (void)validate_images(images, limits); // Complete table admission precedes callbacks.
    if (!reader && std::any_of(images.images.begin(), images.images.end(), [](const auto& image) {
            return image.source == PortableImageSource::resource;
        })) throw std::invalid_argument("portable resource images require an isolated reader");
    PortableImageBindings result; result.limits_ = limits;
    if (PortableImageBindings::declared_metadata_bytes(images.images.size()) > limits.max_metadata_bytes)
        throw std::length_error("portable image bindings metadata budget exceeded");
    for (const auto& image : images.images) {
        auto pixels = image.source == PortableImageSource::rgba
            ? RgbaImage{image.width, image.height, image.pixels, image.opaque_gray8_source, image.texture_alpha}
            : reader(image.resource);
        if (image.source != PortableImageSource::rgba
            && (pixels.texture_alpha != image.texture_alpha
                || (images.version >= 2 && pixels.opaque_gray8_source != image.opaque_gray8_source)
                || pixels.width != image.width || pixels.height != image.height
                || pixels.pixels.size() != rgba_bytes(image.width, image.height, limits)
                || rgba_hash(pixel_view(pixels.pixels)) != image.rgba_sha1))
            throw std::invalid_argument("rebuilt portable image differs from captured RGBA content");
        auto sealed = seal_immutable_rgba(std::make_shared<const RgbaImage>(std::move(pixels)));
        if (image.rgba_sha1.size() == 40) {
            std::memcpy(sealed->immutable_rgba_sha1.data(), image.rgba_sha1.data(), 40);
            sealed->has_immutable_rgba_sha1 = true;
        }
        if (has_cached_zlib(image)) {
            sealed->immutable_zlib_bytes = image.cached_zlib_bytes;
        }
        result.insert(image.id, std::move(sealed), image);
    }
    return result;
}
std::size_t portable_image_payload_bytes(const PortableImages& images, PortableImageLimits limits) {
    const auto budget = validate_images(images, limits);
    auto result = budget.metadata + budget.inline_pixels;
    if (images.version < 3 && std::any_of(images.images.begin(), images.images.end(), [](const auto& image) {
            return image.source == PortableImageSource::rgba && image.pixels.size() >= 4096;
        }))
        result += images.images.size() * (images.version == 1 ? 2 : 1);
    return result;
}
std::string encode_portable_images(const PortableImages& images, PortableImageLimits limits) {
    const auto upper_bound = portable_image_payload_bytes(images, limits);
    std::vector<std::shared_ptr<const std::string>> compressed(images.images.size());
    std::vector<std::size_t> uncached_indices;
    std::size_t uncached_bytes = 0;
    for (std::size_t i = 0; i < images.images.size(); ++i) {
        const auto& image = images.images[i];
        if (image.source != PortableImageSource::rgba || image.pixels.size() < 4096) continue;
        if (has_cached_zlib(image)) {
            compressed[i] = image.cached_zlib_bytes;
        } else if (auto owner = image.source_owner.lock();
                   owner && owner->immutable_self.lock().get() == owner.get()
                   && owner->immutable_zlib_bytes && owner->has_immutable_rgba_sha1
                   && image.rgba_sha1.size() == 40
                   && std::memcmp(owner->immutable_rgba_sha1.data(), image.rgba_sha1.data(), 40) == 0) {
            image.cached_zlib_bytes = owner->immutable_zlib_bytes;
            std::memcpy(image.cached_zlib_sha1.data(), image.rgba_sha1.data(), 40);
            compressed[i] = image.cached_zlib_bytes;
        } else {
            uncached_indices.push_back(i);
            uncached_bytes += image.pixels.size();
        }
    }
    const auto compress_one = [&](std::size_t idx) {
        const auto& image = images.images[idx];
        auto candidate = zlib_compress(pixel_view(image.pixels));
        std::shared_ptr<const std::string> stored;
        if (candidate.size() < image.pixels.size())
            stored = std::make_shared<const std::string>(std::move(candidate));
        else
            stored = std::make_shared<const std::string>();
        if (image.rgba_sha1.size() == 40)
            std::memcpy(image.cached_zlib_sha1.data(), image.rgba_sha1.data(), 40);
        image.cached_zlib_bytes = stored;
        if (auto owner = image.source_owner.lock(); owner && owner->immutable_self.lock().get() == owner.get()) {
            owner->immutable_zlib_bytes = stored;
        }
        compressed[idx] = std::move(stored);
    };
    if (uncached_indices.size() <= 1 || uncached_bytes < 256 * 1024) {
        for (const auto idx : uncached_indices) compress_one(idx);
    } else {
        std::sort(uncached_indices.begin(), uncached_indices.end(), [&](std::size_t a, std::size_t b) {
            return images.images[a].pixels.size() > images.images[b].pixels.size();
        });
        const auto hw = std::max<unsigned>(2u, std::min<unsigned>(16u, std::thread::hardware_concurrency()));
        const auto worker_count = std::min<std::size_t>(uncached_indices.size(), hw);
        std::atomic<std::size_t> cursor{0};
        std::vector<std::exception_ptr> errors(worker_count);
        std::vector<std::thread> workers;
        workers.reserve(worker_count);
        for (std::size_t w = 0; w < worker_count; ++w) {
            workers.emplace_back([&, w]() {
                try {
                    for (;;) {
                        const auto pos = cursor.fetch_add(1, std::memory_order_relaxed);
                        if (pos >= uncached_indices.size()) break;
                        compress_one(uncached_indices[pos]);
                    }
                } catch (...) {
                    errors[w] = std::current_exception();
                }
            });
        }
        for (auto& worker : workers) worker.join();
        for (const auto& error : errors) if (error) std::rethrow_exception(error);
    }
    bool has_compressed = false;
    for (const auto& item : compressed) {
        if (item && !item->empty()) { has_compressed = true; break; }
    }
    const auto version = has_compressed ? std::uint32_t{3}
        : images.version == 3 ? std::uint32_t{2} : images.version;
    if (version == 3) {
        std::size_t metadata = 8;
        for (const auto& image : images.images) {
            charge(metadata, image_record_bytes + 2, limits.max_metadata_bytes, "portable image metadata budget exceeded");
            charge(metadata, image.resource.size(), limits.max_metadata_bytes, "portable image metadata budget exceeded");
        }
    }
    std::string bytes; bytes.reserve(upper_bound);
    write_number(bytes, version, 4); write_number(bytes, images.images.size(), 4);
    for (std::size_t i = 0; i < images.images.size(); ++i) {
        const auto& image = images.images[i];
        write_number(bytes, image.id, 8); write_number(bytes, static_cast<unsigned>(image.source), 1);
        if (version >= 2)
            write_number(bytes, (image.texture_alpha == TextureAlphaRole::rgbx_padding ? 1 : 0)
                | (image.opaque_gray8_source ? 2 : 0), 1);
        const bool is_compressed = compressed[i] && !compressed[i]->empty();
        if (version >= 3) write_number(bytes, is_compressed ? 1 : 0, 1);
        write_number(bytes, image.width, 4); write_number(bytes, image.height, 4);
        write_number(bytes, image.resource.size(), 4); bytes.append(image.resource); bytes.append(image.rgba_sha1);
        const auto pixels = is_compressed ? std::string_view(*compressed[i]) : pixel_view(image.pixels);
        write_number(bytes, pixels.size(), 8); bytes.append(pixels);
    }
    return bytes;
}
PortableImages decode_portable_images(std::string_view payload, PortableImageLimits limits) {
    validate_limits(limits);
    if (payload.size() > limits.max_metadata_bytes + limits.max_rgba_bytes)
        throw std::length_error("portable image wire payload budget exceeded");
    ImageReader reader(payload);
    const auto version = static_cast<std::uint32_t>(reader.number(4));
    const auto count = reader.number(4);
    ImageBudget budget(limits); budget.header(version, static_cast<std::size_t>(count));
    PortableImages result; result.version = version; result.images.reserve(static_cast<std::size_t>(count));
    if (count <= 1 || payload.size() < 64 * 1024) {
        for (std::uint64_t i = 0; i < count; ++i) {
            ImageView image;
            image.id = reader.number(8); image.source = static_cast<PortableImageSource>(reader.number(1));
            if (version >= 2) {
                const auto flags = reader.number(1);
                if (flags & ~std::uint64_t{3}) throw std::invalid_argument("unknown portable image source flags");
                image.texture_alpha = flags & 1 ? TextureAlphaRole::rgbx_padding : TextureAlphaRole::coverage;
                image.opaque_gray8_source = bool(flags & 2);
            }
            const auto encoding = version >= 3 ? reader.number(1) : 0;
            if (encoding > 1) throw std::invalid_argument("unknown portable image pixel encoding");
            if (encoding && image.source != PortableImageSource::rgba)
                throw std::invalid_argument("portable resource image cannot use zlib pixel encoding");
            image.width = static_cast<unsigned>(reader.number(4)); image.height = static_cast<unsigned>(reader.number(4));
            const auto key_length = reader.number(4);
            if (key_length > limits.max_resource_bytes) throw std::length_error("portable resource key wire budget exceeded");
            image.resource = reader.take(key_length); image.hash = reader.take(40);
            const auto pixel_length = reader.number(8);
            if (pixel_length > limits.max_rgba_bytes) throw std::length_error("portable image wire pixel budget exceeded");
            image.pixels = reader.take(pixel_length);
            std::vector<unsigned char> inflated;
            if (encoding) {
                const auto expected = rgba_bytes(image.width, image.height, limits);
                if (expected > limits.max_rgba_bytes - budget.pixels)
                    throw std::length_error("portable image global RGBA budget exceeded");
                inflated = zlib_decompress_bytes(image.pixels, expected);
                image.pixels = pixel_view(inflated);
            }
            budget.add(image);
            PortableImage value;
            value.id = image.id; value.source = image.source; value.width = image.width; value.height = image.height;
            value.resource = image.resource; value.rgba_sha1 = image.hash;
            value.texture_alpha = image.texture_alpha; value.opaque_gray8_source = image.opaque_gray8_source;
            if (encoding) value.pixels = std::move(inflated);
            else value.pixels.assign(image.pixels.begin(), image.pixels.end());
            result.images.push_back(std::move(value));
        }
        if (!reader.empty()) throw std::invalid_argument("portable image payload has trailing bytes");
        return result;
    }
    struct ParsedWireImage {
        ImageView view;
        std::uint64_t encoding = 0;
    };
    std::vector<ParsedWireImage> parsed;
    parsed.reserve(static_cast<std::size_t>(count));
    std::exception_ptr wire_error;
    for (std::uint64_t i = 0; i < count; ++i) {
        try {
            ParsedWireImage item;
            item.view.id = reader.number(8);
            item.view.source = static_cast<PortableImageSource>(reader.number(1));
            if (version >= 2) {
                const auto flags = reader.number(1);
                if (flags & ~std::uint64_t{3}) throw std::invalid_argument("unknown portable image source flags");
                item.view.texture_alpha = flags & 1 ? TextureAlphaRole::rgbx_padding : TextureAlphaRole::coverage;
                item.view.opaque_gray8_source = bool(flags & 2);
            }
            item.encoding = version >= 3 ? reader.number(1) : 0;
            if (item.encoding > 1) throw std::invalid_argument("unknown portable image pixel encoding");
            if (item.encoding && item.view.source != PortableImageSource::rgba)
                throw std::invalid_argument("portable resource image cannot use zlib pixel encoding");
            item.view.width = static_cast<unsigned>(reader.number(4));
            item.view.height = static_cast<unsigned>(reader.number(4));
            const auto key_length = reader.number(4);
            if (key_length > limits.max_resource_bytes) throw std::length_error("portable resource key wire budget exceeded");
            item.view.resource = reader.take(key_length);
            item.view.hash = reader.take(40);
            const auto pixel_length = reader.number(8);
            if (pixel_length > limits.max_rgba_bytes) throw std::length_error("portable image wire pixel budget exceeded");
            item.view.pixels = reader.take(pixel_length);
            parsed.push_back(item);
        } catch (...) {
            wire_error = std::current_exception();
            break;
        }
    }
    std::vector<std::vector<unsigned char>> decoded_pixels(parsed.size());
    std::vector<std::string> hashes(parsed.size());
    std::vector<std::exception_ptr> item_errors(parsed.size());
    std::vector<std::size_t> order(parsed.size());
    for (std::size_t i = 0; i < parsed.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        const auto bytes_a = std::size_t(parsed[a].view.width) * parsed[a].view.height;
        const auto bytes_b = std::size_t(parsed[b].view.width) * parsed[b].view.height;
        return bytes_a > bytes_b;
    });
    const auto hw = std::max<unsigned>(2u, std::min<unsigned>(16u, std::thread::hardware_concurrency()));
    const auto worker_count = std::min<std::size_t>(parsed.size(), hw);
    std::atomic<std::size_t> cursor{0};
    std::vector<std::thread> workers;
    workers.reserve(worker_count);
    for (std::size_t w = 0; w < worker_count; ++w) {
        workers.emplace_back([&]() {
            for (;;) {
                const auto pos = cursor.fetch_add(1, std::memory_order_relaxed);
                if (pos >= order.size()) break;
                const auto idx = order[pos];
                try {
                    const auto& item = parsed[idx];
                    if (item.encoding) {
                        const auto expected = rgba_bytes(item.view.width, item.view.height, limits);
                        decoded_pixels[idx] = zlib_decompress_bytes(item.view.pixels, expected);
                        hashes[idx] = rgba_hash(pixel_view(decoded_pixels[idx]));
                    } else if (item.view.source == PortableImageSource::rgba) {
                        hashes[idx] = rgba_hash(item.view.pixels);
                        decoded_pixels[idx].assign(item.view.pixels.begin(), item.view.pixels.end());
                    }
                } catch (...) {
                    item_errors[idx] = std::current_exception();
                }
            }
        });
    }
    for (auto& worker : workers) worker.join();
    for (std::size_t i = 0; i < parsed.size(); ++i) {
        auto& item = parsed[i];
        if (item.encoding) {
            const auto expected = rgba_bytes(item.view.width, item.view.height, limits);
            if (expected > limits.max_rgba_bytes - budget.pixels)
                throw std::length_error("portable image global RGBA budget exceeded");
            if (item_errors[i]) std::rethrow_exception(item_errors[i]);
            item.view.pixels = pixel_view(decoded_pixels[i]);
        } else if (item_errors[i]) {
            std::rethrow_exception(item_errors[i]);
        }
        budget.add(item.view, hashes[i].empty() ? nullptr : &hashes[i]);
        PortableImage value;
        value.id = item.view.id; value.source = item.view.source;
        value.width = item.view.width; value.height = item.view.height;
        value.resource = item.view.resource; value.rgba_sha1 = item.view.hash;
        value.texture_alpha = item.view.texture_alpha; value.opaque_gray8_source = item.view.opaque_gray8_source;
        value.pixels = std::move(decoded_pixels[i]);
        result.images.push_back(std::move(value));
    }
    if (wire_error) std::rethrow_exception(wire_error);
    if (!reader.empty()) throw std::invalid_argument("portable image payload has trailing bytes");
    return result;
}
} // namespace selenis
