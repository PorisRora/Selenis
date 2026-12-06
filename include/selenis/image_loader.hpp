// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/images.hpp"
#include "selenis/render_types.hpp"
#include "selenis/resources.hpp"
#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace selenis {

enum class ImageFormat { png, jpeg };
enum class ImageLoadStage { request, provider, decode };
enum class ImageLoadErrorCode {
    invalid_request, malformed_image, unsupported_image, budget_exceeded,
    resource_failure, decoder_failure, reentrant_access
};

class ImageLoadError final : public std::runtime_error {
public:
    ImageLoadError(ImageLoadErrorCode code, ImageLoadStage stage,
                   std::string key, std::string message,
                   std::exception_ptr cause = {});
    ImageLoadErrorCode code() const noexcept { return code_; }
    ImageLoadStage stage() const noexcept { return stage_; }
    const std::string& key() const noexcept { return key_; }
    const std::exception_ptr& cause() const noexcept { return cause_; }
private:
    ImageLoadErrorCode code_;
    ImageLoadStage stage_;
    std::string key_;
    std::exception_ptr cause_;
};

struct ImageLoadLimits {
    ImageLimits image;
    std::size_t max_total_encoded_bytes = capacity::request_encoded_bytes;
};

struct LoadedImage {
    // Move the winning candidate's original bytes; never synthesize a PNG.
    std::string encoded;
    std::string resolved_name;
    ImageFormat format = ImageFormat::png;
    RgbaImage image;
};

enum class OrdinaryMaskLoadKind { missing, alpha8, other_format };
struct OrdinaryMaskLoadResult {
    OrdinaryMaskLoadKind kind = OrdinaryMaskLoadKind::missing;
    std::shared_ptr<const OrdinaryMaskImage> mask;
};
// Uses the ordinary image candidate chain. Missing and a decoded non-gray
// surface remain distinct; provider/decode failures keep their typed errors.
// The original command alias is retained separately from the resolved key.
OrdinaryMaskLoadResult load_ordinary_mask(const Resources& resources,
    std::string_view resolved_key, ImageLoadLimits limits = {},
    RenderLimits render_limits = {}, std::string_view requested_resource = {});

// Pure owned-byte decoding: no Resources, aliases, cache, Lua or callbacks.
// Exact-name callers may prefer a suffix-matched codec, then try the registry.
// A nonzero ImageLimits::max_preparation_bytes admits PNG before decoding and
// rejects JPEG before its platform decoder, whose workspace has no hard ceiling.
RgbaImage decode_image(std::string_view bytes, ImageLimits limits = {},
                       std::optional<ImageFormat> preferred = {});
bool jpeg_image_available() noexcept;
// Message-table version from the linked backend; empty when JPEG is disabled.
std::string_view jpeg_image_version() noexcept;

// Serial, non-reentrant loader. Resources must outlive the loader.
// Input is an already-resolved, normalized ordinary resource key.
class ImageLoader final {
public:
    static constexpr std::size_t maximum_candidates = 7;
    explicit ImageLoader(const Resources& resources, ImageLoadLimits limits = {});
    ImageLoader(const ImageLoader&) = delete;
    ImageLoader& operator=(const ImageLoader&) = delete;
    ImageLoader(ImageLoader&&) = delete;
    ImageLoader& operator=(ImageLoader&&) = delete;

    // nullopt means every candidate is missing. Present but undecodable
    // candidates retry; exhaustion throws a typed decode-stage error.
    std::optional<LoadedImage> load(std::string_view resolved_key);
private:
    const Resources& resources_;
    ImageLoadLimits limits_;
    bool busy_ = false;
};

} // namespace selenis
