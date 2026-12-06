// SPDX-License-Identifier: GPL-3.0-or-later
#include "capture_sampling.hpp"
#include "selenis/slot_images.hpp"
#include "selenis/cpu_renderer.hpp"
#include <lodepng.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace selenis {
namespace {
std::size_t add(std::size_t a, std::size_t b, std::size_t limit) {
    if (a > limit || b > limit - a) throw std::length_error("slot image byte budget exceeded");
    return a + b;
}
std::size_t multiply(std::size_t a, std::size_t b, std::size_t limit) {
    if (a && b > limit / a) throw std::length_error("slot image extent overflows budget");
    return a * b;
}
std::size_t pixel_bytes(unsigned width, unsigned height, std::size_t limit) {
    if (!width || !height) throw std::invalid_argument("slot image dimensions must be positive");
    return multiply(multiply(width, height, limit), 4, limit);
}
void validate_source(unsigned width, unsigned height, const std::vector<unsigned char>& pixels,
    RenderLimits limits) {
    if (!limits.max_dimension || !limits.max_frame_bytes)
        throw std::invalid_argument("slot thumbnail limits must be positive");
    if (width > limits.max_dimension || height > limits.max_dimension)
        throw std::length_error("slot thumbnail source dimensions exceed budget");
    if (pixels.size() != pixel_bytes(width, height, limits.max_frame_bytes))
        throw std::invalid_argument("slot thumbnail source storage differs from dimensions");
}
unsigned source_coordinate(unsigned at, unsigned destination, unsigned source) noexcept {
    // floor((at + .5) * source / destination), with finite integer intermediates.
    const auto product = static_cast<std::uint64_t>(at) * source;
    const auto whole = product / destination;
    const auto fraction = ((product % destination) * 2 + source)
        / (static_cast<std::uint64_t>(destination) * 2);
    return static_cast<unsigned>(whole + fraction);
}
void validate_association(const std::vector<unsigned char>& pixels) {
    for (std::size_t i = 0; i < pixels.size(); i += 4) {
        const auto alpha = pixels[i + 3];
        if (alpha && (pixels[i] > alpha || pixels[i + 1] > alpha || pixels[i + 2] > alpha))
            throw std::invalid_argument("slot frame contains unassociated color bytes");
    }
}
enum class SourceAlpha { associated, coverage, rgbx_padding };
RgbaImage thumbnail(unsigned source_width, unsigned source_height,
    const std::vector<unsigned char>& pixels, SourceAlpha source_alpha, unsigned width, unsigned height,
    RenderLimits limits) {
    validate_source(source_width, source_height, pixels, limits);
    if (width > limits.max_dimension || height > limits.max_dimension)
        throw std::length_error("slot thumbnail destination dimensions exceed budget");
    const auto size = pixel_bytes(width, height, limits.max_frame_bytes);
    if (source_alpha == SourceAlpha::associated) {
        // Validate the associated contract before allocating a result. Zero
        // alpha gets canonical zero even if an external producer retained RGB.
        validate_association(pixels);
    }
    RgbaImage result; result.width = width; result.height = height; result.pixels.resize(size);
    for (unsigned y = 0; y < height; ++y) {
        const auto sy = height == source_height ? y : source_coordinate(y, height, source_height);
        for (unsigned x = 0; x < width; ++x) {
            const auto sx = width == source_width ? x : source_coordinate(x, width, source_width);
            const auto from = (static_cast<std::size_t>(sy) * source_width + sx) * 4;
            const auto to = (static_cast<std::size_t>(y) * width + x) * 4;
            const auto alpha = source_alpha == SourceAlpha::rgbx_padding
                ? static_cast<unsigned char>(255) : pixels[from + 3];
            result.pixels[to + 3] = alpha;
            for (unsigned c = 0; c < 3; ++c)
                result.pixels[to + c] = !alpha ? 0 : source_alpha == SourceAlpha::associated && alpha != 255
                    ? static_cast<unsigned char>((static_cast<unsigned>(pixels[from + c]) * 255 + alpha / 2) / alpha)
                    : pixels[from + c];
        }
    }
    return result;
}
void be32(std::string& out, std::uint32_t value) {
    for (unsigned i = 4; i; --i) out.push_back(static_cast<char>(value >> ((i - 1) * 8)));
}
void end_chunk(std::string& out, std::size_t type_start) {
    const auto* start = reinterpret_cast<const unsigned char*>(out.data() + type_start);
    be32(out, lodepng_crc32(start, out.size() - type_start));
}
class Adler32 {
public:
    void append(std::string& out, const unsigned char* bytes, std::size_t count) {
        out.append(reinterpret_cast<const char*>(bytes), count);
        // RFC1950's bounded sum interval avoids overflow without a modulo for
        // every pixel byte. All input rows feed the same checksum state.
        while (count) {
            const auto part = std::min<std::size_t>(count, 5552);
            for (std::size_t i = 0; i < part; ++i) { first_ += bytes[i]; second_ += first_; }
            first_ %= 65521; second_ %= 65521;
            bytes += part; count -= part;
        }
    }
    std::uint32_t value() const noexcept { return (second_ << 16) | first_; }
private:
    std::uint32_t first_ = 1, second_ = 0;
};
} // namespace
RgbaImage slot_thumbnail(const PixelFrame& source, unsigned width, unsigned height, RenderLimits limits) {
    return thumbnail(source.width, source.height, source.pixels, SourceAlpha::associated, width, height, limits);
}
RgbaImage slot_thumbnail(const RgbaImage& source, unsigned width, unsigned height, RenderLimits limits) {
    SourceAlpha alpha;
    switch (source.texture_alpha) {
    case TextureAlphaRole::coverage: alpha = SourceAlpha::coverage; break;
    case TextureAlphaRole::rgbx_padding: alpha = SourceAlpha::rgbx_padding; break;
    default: throw std::invalid_argument("slot thumbnail has an unknown texture alpha role");
    }
    return thumbnail(source.width, source.height, source.pixels, alpha, width, height, limits);
}
namespace {
FloatRect screenshot_region(unsigned width, unsigned height, float anchor_x, float anchor_y, RenderLimits limits) {
    if (!std::isfinite(anchor_x) || !std::isfinite(anchor_y))
        throw std::invalid_argument("screenshot anchors must be finite");
    const auto content_width = std::fma(-2.0f, anchor_x, static_cast<float>(width));
    const auto content_height = std::fma(-2.0f, anchor_y, static_cast<float>(height));
    if (content_width<1 || content_height<1 || content_width>limits.max_dimension
        || content_height>limits.max_dimension)
        throw std::length_error("screenshot content extent exceeds frame budget");
    return {anchor_x,anchor_y,content_width,content_height};
}
RgbaImage scale_screenshot_region(const RgbaImage& source, FloatRect region,
    unsigned width, unsigned height, RenderLimits limits, bool associated = false) {
    const auto scale = associated ? scale_associated_cpu_surface_linear : scale_cpu_surface_linear;
    if (region.x<0 || region.y<0) {
        const auto w = static_cast<unsigned>(std::ceil(region.width));
        const auto h = static_cast<unsigned>(std::ceil(region.height));
        RgbaImage padded{w,h,{}};
        padded.pixels.resize(pixel_bytes(w,h,limits.max_frame_bytes),0);
        const auto sx=static_cast<unsigned>(std::max(0.0,region.x));
        const auto sy=static_cast<unsigned>(std::max(0.0,region.y));
        const auto dx = static_cast<unsigned>(std::ceil(std::max(0.0, -region.x)));
        const auto dy = static_cast<unsigned>(std::ceil(std::max(0.0, -region.y)));
        if (sx<source.width && sy<source.height && dx<w && dy<h) {
            const auto copy_width=std::min(source.width-sx,w-dx);
            const auto copy_height=std::min(source.height-sy,h-dy);
            for (unsigned y=0;y<copy_height;++y)
                std::copy_n(source.pixels.data()+(std::size_t(sy+y)*source.width+sx)*4,
                    std::size_t(copy_width)*4,padded.pixels.data()+(std::size_t(dy+y)*w+dx)*4);
        }
        return scale(padded,{0,0,double(w),double(h)},width,height,limits);
    }
    return scale(source,region,width,height,limits);
}
} // namespace
RgbaImage screenshot_image(const PixelFrame& frame, float anchor_x, float anchor_y,
    unsigned width, unsigned height, RenderLimits limits) {
    const auto region=screenshot_region(frame.width,frame.height,anchor_x,anchor_y,limits);
    const auto source=slot_thumbnail(frame,frame.width,frame.height,limits);
    return scale_screenshot_region(source,region,width,height,limits);
}
RgbaImage scale_associated_capture(const RgbaImage& source, float anchor_x, float anchor_y,
    unsigned width, unsigned height, RenderLimits limits) {
    validate_source(source.width,source.height,source.pixels,limits);
    validate_association(source.pixels);
    const auto region=screenshot_region(source.width,source.height,anchor_x,anchor_y,limits);
    return scale_screenshot_region(source,region,width,height,limits,true);
}
RgbaImage scale_captured_screenshot(const RgbaImage& source, float anchor_x, float anchor_y,
    unsigned width, unsigned height, RenderLimits limits) {
    const auto region=screenshot_region(source.width,source.height,anchor_x,anchor_y,limits);
    // The padded branch reads the original rows before calling the scaler.
    validate_source(source.width,source.height,source.pixels,limits);
    if (source.texture_alpha != TextureAlphaRole::coverage)
        throw std::invalid_argument("screenshot scaling requires a straight RGBA capture");
    return scale_screenshot_region(source,region,width,height,limits);
}
std::string encode_slot_png(const RgbaImage& image, std::size_t max_bytes) {
    if (image.texture_alpha != TextureAlphaRole::coverage)
        throw std::invalid_argument("slot PNG requires coverage alpha; convert padding sources to a thumbnail first");
    // PNG dimensions and IDAT lengths use signed-safe 31-bit extents. In the
    // embedding these are normally much tighter than the format ceiling.
    constexpr auto format_limit = std::size_t(0x7fffffff);
    if (!max_bytes) throw std::invalid_argument("slot PNG output budget must be positive");
    if (image.width > format_limit || image.height > format_limit)
        throw std::length_error("slot PNG dimensions exceed format bounds");
    const auto pixels = pixel_bytes(image.width, image.height, std::numeric_limits<std::size_t>::max());
    if (image.pixels.size() != pixels) throw std::invalid_argument("slot PNG storage differs from dimensions");
    const auto row = add(multiply(image.width, 4, max_bytes), 1, max_bytes);
    const auto raw = multiply(row, image.height, max_bytes);
    const auto blocks = raw / 65535 + (raw % 65535 != 0);
    const auto deflate_bytes = add(raw, multiply(blocks, 5, max_bytes), max_bytes);
    const auto zlib_bytes = add(deflate_bytes, 6, max_bytes);
    if (zlib_bytes > format_limit) throw std::length_error("slot PNG IDAT exceeds format bounds");
    const auto total = add(zlib_bytes, 57, max_bytes); // signature + IHDR + IDAT/IEND framing
    std::string result; result.reserve(total);
    result.append("\x89PNG\r\n\x1a\n", 8);
    be32(result, 13); auto chunk_start = result.size(); result.append("IHDR", 4);
    be32(result, image.width); be32(result, image.height);
    result.append("\x08\x06\0\0\0", 5); end_chunk(result, chunk_start);
    be32(result, static_cast<std::uint32_t>(zlib_bytes)); chunk_start = result.size(); result.append("IDAT", 4);
    result.append("\x78\x01", 2);
    Adler32 checksum;
    const unsigned char filter = 0;
    std::size_t remaining = raw, row_offset = 0, pixel_offset = 0;
    while (remaining) {
        auto block = std::min<std::size_t>(remaining, 65535);
        result.push_back(block == remaining ? '\1' : '\0');
        const auto length = static_cast<std::uint16_t>(block);
        result.push_back(static_cast<char>(length)); result.push_back(static_cast<char>(length >> 8));
        const auto inverse = static_cast<std::uint16_t>(~length);
        result.push_back(static_cast<char>(inverse)); result.push_back(static_cast<char>(inverse >> 8));
        remaining -= block;
        while (block) {
            if (!row_offset) { checksum.append(result, &filter, 1); row_offset = 1; --block; }
            if (!block) break;
            const auto part = std::min(block, row - row_offset);
            checksum.append(result, image.pixels.data() + pixel_offset, part);
            pixel_offset += part; row_offset += part; block -= part;
            if (row_offset == row) row_offset = 0;
        }
    }
    be32(result, checksum.value()); end_chunk(result, chunk_start);
    be32(result, 0); chunk_start = result.size(); result.append("IEND", 4); end_chunk(result, chunk_start);
    if (result.size() != total) throw std::logic_error("slot PNG framing extent differs from preflight");
    return result;
}
} // namespace selenis
