// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/resources.hpp"
#include "pf8_payload.hpp"
#include <array>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace selenis::detail {
inline void validate_stream_limits(const ResourceStreamLimits& limits) {
    if (!limits.max_file_bytes || !limits.max_read_bytes || !limits.max_buffer_bytes)
        throw std::invalid_argument("resource stream limits must be positive");
}
// Shared immutable storage prevents a stream from borrowing a destroyed mount.
class MemoryResourceStream final : public ResourceStream {
public:
    MemoryResourceStream(std::shared_ptr<const std::string> bytes, std::size_t offset,
                         std::size_t amount, ResourceStreamLimits limits,
                         std::optional<std::array<unsigned char, 20>> mask = {})
        : ResourceStream(amount, limits), bytes_(std::move(bytes)), offset_(offset), mask_(mask) {
        if (!bytes_ || offset_ > bytes_->size() || amount > bytes_->size() - offset_)
            throw std::invalid_argument("resource stream extent is outside immutable storage");
    }
private:
    void read_chunk(std::uint64_t offset, char* destination, std::size_t count) const override {
        std::memcpy(destination, bytes_->data() + offset_ + static_cast<std::size_t>(offset), count);
        if (mask_)
            xor_pf8_payload(destination, count, *mask_, offset);
    }
    std::shared_ptr<const std::string> bytes_;
    std::size_t offset_;
    std::optional<std::array<unsigned char, 20>> mask_;
};
}
