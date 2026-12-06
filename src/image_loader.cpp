// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/image_loader.hpp"
#include "game_png.hpp"
#include "image_load_request.hpp"
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <utility>
#if defined(SELENIS_JPEG) && SELENIS_JPEG
#include "jpeg_pod.h"
#endif

namespace selenis {
ImageLoadError::ImageLoadError(ImageLoadErrorCode code, ImageLoadStage stage,
                              std::string key, std::string message,
                              std::exception_ptr cause)
    : std::runtime_error(message.substr(0, 2048)), code_(code), stage_(stage),
      key_(std::move(key)), cause_(std::move(cause)) {}

namespace {
using Code = ImageLoadErrorCode;
[[noreturn]] void fail(Code code, const char* message, std::exception_ptr cause = {}) {
    throw ImageLoadError(code, ImageLoadStage::decode, "", message, std::move(cause));
}
void validate(ImageLimits limits) {
    if (!limits.max_file_bytes || !limits.max_dimension || !limits.max_rgba_bytes || !limits.max_chunks
        || !limits.max_icc_bytes)
        throw ImageLoadError(Code::invalid_request, ImageLoadStage::request, "", "image limits must be positive");
}
RgbaImage png(std::string_view bytes, ImageLimits limits, bool game_asset) {
    try {
        return game_asset ? detail::decode_game_png(bytes, limits) : decode_png_rgba(bytes, limits);
    }
    catch (const std::bad_alloc&) { throw; }
    catch (const std::length_error& error) {
        throw ImageLoadError(Code::budget_exceeded, ImageLoadStage::decode, "", error.what(), std::current_exception());
    }
    catch (const std::invalid_argument& error) {
        throw ImageLoadError(Code::malformed_image, ImageLoadStage::decode, "", error.what(), std::current_exception());
    }
    catch (...) { fail(Code::decoder_failure, "PNG internal decoder failure", std::current_exception()); }
}
#if defined(SELENIS_JPEG) && SELENIS_JPEG
struct JpegDestination {
    RgbaPixels pixels;
    std::exception_ptr error;
};

ArbJpegBuffer allocate_jpeg_output(void* user, std::size_t size) noexcept {
    auto& dest = *static_cast<JpegDestination*>(user);
    try {
        dest.pixels.resize(size);
        return {dest.pixels.data(), dest.pixels.size()};
    } catch (...) {
        dest.error = std::current_exception();
        return {nullptr, 0};
    }
}
#endif

RgbaImage jpeg(std::string_view bytes, ImageLimits limits) {
#if defined(SELENIS_JPEG) && SELENIS_JPEG
    if (limits.max_preparation_bytes)
        fail(Code::unsupported_image, "JPEG decoder workspace cannot honor an explicit preparation ceiling");
    JpegDestination destination;
    const auto result = selenis_decode_jpeg_into(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(),
        {limits.max_dimension, limits.max_rgba_bytes, 64, limits.max_chunks}, allocate_jpeg_output, &destination);
    if (destination.error) std::rethrow_exception(destination.error);
    switch (result.status) {
    case SELENIS_JPEG_OK: break;
    case SELENIS_JPEG_MALFORMED: fail(Code::malformed_image, result.message);
    case SELENIS_JPEG_UNSUPPORTED: fail(Code::unsupported_image, result.message);
    case SELENIS_JPEG_BUDGET: fail(Code::budget_exceeded, result.message);
    case SELENIS_JPEG_ALLOCATION: throw std::bad_alloc();
    case SELENIS_JPEG_RESOURCE: fail(Code::resource_failure, result.message);
    case SELENIS_JPEG_INVARIANT: fail(Code::decoder_failure, result.message);
    default: fail(Code::decoder_failure, "unknown JPEG boundary status");
    }
    if (!result.bytes || result.bytes != destination.pixels.size() || result.pixels != destination.pixels.data())
        fail(Code::decoder_failure, "JPEG returned inconsistent destination storage");
    RgbaImage image;
    image.width = result.width;
    image.height = result.height;
    image.pixels = std::move(destination.pixels);
    return image;
#else
    (void)bytes;
    (void)limits;
    fail(Code::unsupported_image, "JPEG backend is not compiled");
#endif
}
RgbaImage one(ImageFormat format, std::string_view bytes, ImageLimits limits, bool game_asset) {
    return format == ImageFormat::png ? png(bytes, limits, game_asset) : jpeg(bytes, limits);
}
void validate_pixels(const RgbaImage& image, ImageLimits limits) {
    if (!image.width || !image.height || image.width > limits.max_dimension || image.height > limits.max_dimension)
        fail(Code::decoder_failure, "decoder output dimensions are inconsistent");
    const auto width = static_cast<std::size_t>(image.width);
    if (width > std::numeric_limits<std::size_t>::max() / image.height
        || width * image.height > std::numeric_limits<std::size_t>::max() / 4)
        fail(Code::budget_exceeded, "decoder output size overflow");
    const auto bytes = width * image.height * 4;
    if (bytes > limits.max_rgba_bytes) fail(Code::budget_exceeded, "decoder output exceeds budget");
    if (image.pixels.size() != bytes) fail(Code::decoder_failure, "decoder returned inconsistent pixel storage");
}
} // namespace

bool jpeg_image_available() noexcept {
#if defined(SELENIS_JPEG) && SELENIS_JPEG
    return true;
#else
    return false;
#endif
}

std::string_view jpeg_image_version() noexcept {
#if defined(SELENIS_JPEG) && SELENIS_JPEG
    return selenis_jpeg_version();
#else
    return {};
#endif
}

namespace {
struct Decoded {
    ImageFormat format;
    RgbaImage image;
};
bool retryable(Code code) noexcept {
    return code == Code::malformed_image || code == Code::unsupported_image;
}
bool signature(ImageFormat format, std::string_view bytes) noexcept {
    if (format == ImageFormat::png)
        return bytes.size() >= 8 && bytes.substr(0, 8) == std::string_view("\x89PNG\r\n\x1a\n", 8);
    return bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xff
        && static_cast<unsigned char>(bytes[1]) == 0xd8;
}
std::optional<ImageFormat> suffix_format(std::string_view key) noexcept {
    const auto dot = key.rfind('.');
    if (dot == std::string_view::npos) return {};
    const auto suffix = key.substr(dot);
    if (suffix == ".png" || suffix == ".PNG") return ImageFormat::png;
    if (suffix == ".jpg" || suffix == ".jpeg" || suffix == ".JPG" || suffix == ".JPEG")
        return ImageFormat::jpeg;
    return {};
}
Decoded decode_registry(std::string_view bytes, ImageLimits limits, std::optional<ImageFormat> preferred,
                        bool game_asset) {
    validate(limits);
    if (preferred && *preferred != ImageFormat::png && *preferred != ImageFormat::jpeg)
        throw ImageLoadError(Code::invalid_request, ImageLoadStage::request, "", "invalid preferred image codec");
    if (bytes.size() > limits.max_file_bytes) fail(Code::budget_exceeded, "encoded image file limit exceeded");
    ImageFormat order[2] = {ImageFormat::png, ImageFormat::jpeg};
    if (preferred && *preferred == ImageFormat::jpeg && jpeg_image_available())
        std::swap(order[0], order[1]);
    std::exception_ptr last_error;
    std::exception_ptr content_error;
    for (const auto format : order) {
        if (format == ImageFormat::jpeg && !jpeg_image_available()) continue;
        std::optional<RgbaImage> decoded;
        try { decoded.emplace(one(format, bytes, limits, game_asset)); }
        catch (const ImageLoadError& error) {
            if (!retryable(error.code())) throw;
            last_error = std::current_exception();
            if (signature(format, bytes)) content_error = last_error;
            continue;
        }
        validate_pixels(*decoded, limits);
        return {format, std::move(*decoded)};
    }
    if (!jpeg_image_available() && signature(ImageFormat::jpeg, bytes))
        fail(Code::unsupported_image, "JPEG backend is not compiled");
    if (content_error) std::rethrow_exception(content_error);
    if (last_error) std::rethrow_exception(last_error);
    fail(Code::unsupported_image, "no image decoder is enabled");
}

class BusyGuard {
public:
    explicit BusyGuard(bool& busy) noexcept : busy_(busy) { busy_ = true; }
    ~BusyGuard() { busy_ = false; }
    BusyGuard(const BusyGuard&) = delete;
    BusyGuard& operator=(const BusyGuard&) = delete;
private:
    bool& busy_;
};
} // namespace

RgbaImage decode_image(std::string_view bytes, ImageLimits limits, std::optional<ImageFormat> preferred) {
    return decode_registry(bytes, limits, preferred, false).image;
}

ImageLoader::ImageLoader(const Resources& resources, ImageLoadLimits limits)
    : resources_(resources), limits_(limits) {
    validate(limits_.image);
    if (!limits_.max_total_encoded_bytes)
        throw ImageLoadError(Code::invalid_request, ImageLoadStage::request, "", "total encoded byte limit must be positive");
}

std::optional<LoadedImage> ImageLoader::load(std::string_view resolved_key) {
    if (busy_)
        throw ImageLoadError(Code::reentrant_access, ImageLoadStage::request, "", "image loader reentry is forbidden");
    BusyGuard guard(busy_);
    detail::ImageLoadRequest request(resources_, resolved_key, limits_);
    while (auto candidate = request.next()) {
        if (auto decoded = request.decode(*candidate))
            return LoadedImage{std::move(candidate->encoded), std::move(candidate->key),
                               decoded->format, std::move(decoded->image)};
    }
    return {};
}

namespace {
template<class Read>
void read_image_candidate(const std::string& key, Read&& read) {
    try { read(); }
    catch (const std::bad_alloc&) { throw; }
    catch (const std::length_error& error) {
        throw ImageLoadError(Code::budget_exceeded, ImageLoadStage::provider, key, error.what(), std::current_exception());
    }
    catch (const ImageLoadError& error) {
        if (error.code() == Code::reentrant_access) throw;
        const auto code = error.code() == Code::budget_exceeded ? Code::budget_exceeded : Code::resource_failure;
        throw ImageLoadError(code, ImageLoadStage::provider, key, error.what(), std::current_exception());
    }
    catch (const std::exception& error) {
        throw ImageLoadError(Code::resource_failure, ImageLoadStage::provider, key, error.what(), std::current_exception());
    }
    catch (...) {
        throw ImageLoadError(Code::resource_failure, ImageLoadStage::provider, key, "resource provider failed", std::current_exception());
    }
}
}

std::size_t detail::ImageCandidate::encoded_size() const noexcept {
    return packed_stream ? static_cast<std::size_t>(packed_stream->size()) : encoded.size();
}

void detail::ImageCandidate::read_packed(char* destination) const {
    read_image_candidate(key, [&] {
        if (packed_stream->read_at(0, destination, encoded_size()) != encoded_size())
            throw std::runtime_error("short read inside packed image extent");
    });
}

detail::ImageLoadRequest::ImageLoadRequest(const Resources& resources, std::string_view key,
                                         ImageLoadLimits limits, bool defer_first_pack_read)
    : resources_(resources), limits_(limits), defer_first_pack_read_(defer_first_pack_read) {
    validate(limits_.image);
    if (!limits_.max_total_encoded_bytes)
        throw ImageLoadError(Code::invalid_request, ImageLoadStage::request, "", "total encoded byte limit must be positive");
    try {
        base_ = resource_key(key);
        if (base_ != key)
            throw std::invalid_argument("image request must already be normalized");
    } catch (const std::invalid_argument& error) {
        throw ImageLoadError(Code::invalid_request, ImageLoadStage::request, "", error.what(), std::current_exception());
    }
}

std::optional<detail::ImageCandidate> detail::ImageLoadRequest::next() {
    return next_candidate(nullptr);
}

std::optional<detail::ImageCandidate> detail::ImageLoadRequest::next_immutable(
    std::shared_ptr<const void>& owner) {
    return next_candidate(&owner);
}

std::optional<detail::ImageCandidate> detail::ImageLoadRequest::next_candidate(
    std::shared_ptr<const void>* immutable_owner) {
    struct Candidate { const char* suffix; ImageFormat format; };
    constexpr Candidate suffixes[] = {
        {".png", ImageFormat::png}, {".PNG", ImageFormat::png},
        {".jpg", ImageFormat::jpeg}, {".jpeg", ImageFormat::jpeg},
        {".JPG", ImageFormat::jpeg}, {".JPEG", ImageFormat::jpeg}
    };
    const auto count = jpeg_image_available() ? ImageLoader::maximum_candidates : std::size_t{3};
    const auto defer_pack_read = std::exchange(defer_first_pack_read_, false);
    while (index_ < count) {
        const auto index = index_++;
        std::string key = base_;
        if (index) {
            const std::string_view suffix = suffixes[index - 1].suffix;
            if (suffix.size() > 1024 - base_.size())
                throw ImageLoadError(Code::budget_exceeded, ImageLoadStage::request, base_, "appended image key exceeds resource path limit");
            key.append(suffix);
        }
        std::shared_ptr<const void> owner;
        if (immutable_owner) {
            auto identity = resources_.immutable_identity(key);
            if (!identity || identity->key != key || !identity->owner) {
                if (resources_.contains(key)) return {};
                continue;
            }
            owner = std::move(identity->owner);
        }
        std::optional<std::string> bytes;
        std::unique_ptr<ResourceStream> stream;
        read_image_candidate(key, [&] {
            if (defer_pack_read) stream = resources_.open_pack_member(key);
            if (!stream) bytes = resources_.read(key);
        });
        if (!stream && !bytes) continue;
        const auto amount = stream ? stream->size() : bytes->size();
        if (amount > limits_.image.max_file_bytes || amount > limits_.max_total_encoded_bytes - total_)
            throw ImageLoadError(Code::budget_exceeded, ImageLoadStage::decode, key, "encoded image candidate byte budget exceeded");
        total_ += static_cast<std::size_t>(amount);
        const auto preferred = index ? std::optional<ImageFormat>(suffixes[index - 1].format) : suffix_format(key);
        if (immutable_owner) *immutable_owner = std::move(owner);
        return ImageCandidate{bytes ? std::move(*bytes) : std::string{}, std::move(key), preferred, index == 0, std::move(stream)};
    }
    if (content_error_) std::rethrow_exception(content_error_);
    if (last_error_) std::rethrow_exception(last_error_);
    return {};
}

std::optional<detail::DecodedImageCandidate> detail::ImageLoadRequest::decode(const ImageCandidate& candidate,
                                                                          std::optional<std::size_t> pixel_budget) {
    return decode_bytes(candidate, candidate.encoded, pixel_budget);
}

std::optional<detail::DecodedImageCandidate> detail::ImageLoadRequest::decode(const ImageCandidate& candidate,
    std::string_view bytes, std::size_t pixel_budget) {
    return decode_bytes(candidate, bytes, pixel_budget);
}

std::optional<detail::DecodedImageCandidate> detail::ImageLoadRequest::decode_bytes(const ImageCandidate& candidate,
    std::string_view bytes, std::optional<std::size_t> pixel_budget) {
    auto limits = limits_.image;
    if (pixel_budget) limits.max_rgba_bytes = std::min(limits.max_rgba_bytes, *pixel_budget);
    if (!limits.max_rgba_bytes)
        throw ImageLoadError(ImageLoadErrorCode::budget_exceeded, ImageLoadStage::decode,
            candidate.key, "surface pixel budget is exhausted");
    std::optional<Decoded> decoded;
    try {
        if (candidate.exact)
            decoded.emplace(decode_registry(bytes, limits, candidate.preferred, true));
        else
            decoded.emplace(Decoded{*candidate.preferred, one(*candidate.preferred, bytes, limits, true)});
    } catch (const ImageLoadError& error) {
        std::exception_ptr selected;
        const auto cause = std::current_exception();
        // Diagnostic allocation failures must abort rather than cause fallback.
        try { throw ImageLoadError(error.code(), error.stage(), candidate.key, error.what(), cause); }
        catch (const ImageLoadError&) { selected = std::current_exception(); }
        if (!retryable(error.code())) std::rethrow_exception(selected);
        last_error_ = selected;
        if ((candidate.exact && (signature(ImageFormat::png, bytes) || signature(ImageFormat::jpeg, bytes)))
            || (!candidate.exact && signature(*candidate.preferred, bytes)))
            content_error_ = selected;
        return {};
    }
    try { validate_pixels(decoded->image, limits); }
    catch (const ImageLoadError& error) {
        throw ImageLoadError(error.code(), error.stage(), candidate.key, error.what(), std::current_exception());
    }
    return DecodedImageCandidate{decoded->format, std::move(decoded->image)};
}
} // namespace selenis
