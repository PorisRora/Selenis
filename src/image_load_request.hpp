// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/image_loader.hpp"

namespace selenis::detail {
struct ImageCandidate {
    std::string encoded;
    std::string key;
    std::optional<ImageFormat> preferred;
    bool exact = false;
    std::unique_ptr<ResourceStream> packed_stream{};
    std::size_t encoded_size() const noexcept;
    void read_packed(char* destination) const;
};
struct DecodedImageCandidate {
    ImageFormat format;
    RgbaImage image;
};

// Candidate selection stays on the resource owner. A pinned first pack member
// can supply its bytes on the worker; retries still use the owner lookup.
class ImageLoadRequest final {
public:
    ImageLoadRequest(const Resources& resources, std::string_view key, ImageLoadLimits limits,
                     bool defer_first_pack_read = false);
    std::optional<ImageCandidate> next();
    // Speculative preparation stops at a present resource without an immutable
    // identity. It must not read mutable candidates ahead of their consumer.
    std::optional<ImageCandidate> next_immutable(std::shared_ptr<const void>& owner);
    std::optional<DecodedImageCandidate> decode(const ImageCandidate& candidate,
        std::optional<std::size_t> pixel_budget = {});
    std::optional<DecodedImageCandidate> decode(const ImageCandidate& candidate, std::string_view bytes,
        std::size_t pixel_budget);
private:
    std::optional<ImageCandidate> next_candidate(std::shared_ptr<const void>* immutable_owner);
    std::optional<DecodedImageCandidate> decode_bytes(const ImageCandidate& candidate, std::string_view bytes,
        std::optional<std::size_t> pixel_budget);
    const Resources& resources_;
    ImageLoadLimits limits_;
    std::string base_;
    std::size_t index_ = 0, total_ = 0;
    bool defer_first_pack_read_;
    std::exception_ptr last_error_, content_error_;
};
}
