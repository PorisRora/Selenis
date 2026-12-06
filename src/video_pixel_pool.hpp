// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/images.hpp"
#include <cstdint>
#include <mutex>
#include <stdexcept>

namespace selenis::detail {
// Only the bytes are recycled. Scene snapshots and the renderer can keep the
// published image alive for longer than either the decoder or its track.
class VideoPixelPool : public std::enable_shared_from_this<VideoPixelPool> {
    struct Buffer {
        RgbaPixels pixels;
        std::unique_ptr<Buffer> next;
    };
    struct ReturnBuffer {
        std::shared_ptr<VideoPixelPool> pool;
        std::unique_ptr<Buffer> buffer;
        void operator()(RgbaImage* image) noexcept {
            image->pixels.swap(buffer->pixels);
            delete image;
            pool->recycle(std::move(buffer));
            pool.reset();
        }
    };
public:
    explicit VideoPixelPool(std::size_t limit) : limit_(limit) {}
    bool owns(const std::shared_ptr<const RgbaImage>& image) const noexcept {
        const auto* owner = std::get_deleter<ReturnBuffer>(image);
        return owner && owner->pool.get() == this;
    }
    // The service counts pictures from non-pooled decoders with its existing
    // retention rules. Free blocks yield to those reservations immediately.
    std::size_t account_external(std::size_t bytes) {
        std::lock_guard<std::mutex> lock(mutex_);
        external_ = bytes;
        trim_locked(0);
        return bytes > SIZE_MAX - resident_ ? SIZE_MAX : bytes + resident_;
    }
    bool can_acquire(std::size_t bytes) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto used = resident_ - free_bytes_;
        return external_ <= limit_ && used <= limit_ - external_ && bytes <= limit_ - external_ - used;
    }
    std::shared_ptr<RgbaImage> acquire(unsigned width, unsigned height) {
        return acquire(width, height, 4);
    }
    std::shared_ptr<std::vector<unsigned char>> acquire_luma(unsigned width, unsigned height) {
        auto storage = acquire(width, height, 1);
        return {storage, &storage->pixels.vector()};
    }
    void close() {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = true;
        while (free_) discard_one();
    }
private:
    std::shared_ptr<RgbaImage> acquire(unsigned width, unsigned height, unsigned channels) {
        const auto size = std::uint64_t(width) * height;
        if (!size || size > SIZE_MAX / channels) throw std::length_error("video image byte extent overflow");
        const auto bytes = static_cast<std::size_t>(size) * channels;
        auto image = std::make_unique<RgbaImage>();
        image->width = width;
        image->height = height;
        auto pool = shared_from_this();
        std::unique_ptr<Buffer> buffer;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto* cursor = &free_;
            while (*cursor && (*cursor)->pixels.size() != bytes) cursor = &(*cursor)->next;
            if (*cursor) {
                buffer = std::move(*cursor);
                *cursor = std::move(buffer->next);
                free_bytes_ -= buffer->pixels.capacity();
            } else {
                trim_locked(bytes);
                if (external_ > limit_ || resident_ > limit_ - external_ || bytes > limit_ - external_ - resident_)
                    throw std::length_error("video pending-frame/image byte limit exceeded");
                resident_ += bytes;
            }
        }
        if (!buffer) {
            try {
                buffer = std::make_unique<Buffer>();
                buffer->pixels.resize(bytes);
                const auto extra = buffer->pixels.capacity() - bytes;
                if (extra) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    trim_locked(extra);
                    if (external_ > limit_ || resident_ > limit_ - external_ || extra > limit_ - external_ - resident_)
                        throw std::length_error("video pending-frame/image byte limit exceeded");
                    resident_ += extra;
                }
            } catch (...) {
                std::lock_guard<std::mutex> lock(mutex_);
                resident_ -= bytes;
                throw;
            }
        }
        buffer->pixels.swap(image->pixels);
        return {image.release(), ReturnBuffer{std::move(pool), std::move(buffer)}};
    }
    void discard_one() noexcept {
        auto item = std::move(free_);
        free_ = std::move(item->next);
        resident_ -= item->pixels.capacity();
        free_bytes_ -= item->pixels.capacity();
    }
    void trim_locked(std::size_t requested) {
        while (free_ && (external_ > limit_ || resident_ > limit_ - external_ || requested > limit_ - external_ - resident_))
            discard_one();
    }
    void recycle(std::unique_ptr<Buffer> buffer) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            resident_ -= buffer->pixels.capacity();
            return;
        }
        free_bytes_ += buffer->pixels.capacity();
        buffer->next = std::move(free_);
        free_ = std::move(buffer);
        trim_locked(0);
    }
    const std::size_t limit_;
    mutable std::mutex mutex_;
    std::size_t resident_ = 0, free_bytes_ = 0, external_ = 0;
    bool closed_ = false;
    std::unique_ptr<Buffer> free_;
};
}
