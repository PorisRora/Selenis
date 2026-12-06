// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/freetype_font.hpp"
#include "selenis/font_state.hpp"
#include <algorithm>
#include <array>
#include <cfenv>
#include <cmath>
#include <limits>

namespace selenis {
namespace {
using Error = FreeTypeFontErrorCode;
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559,
              "font pixels require IEEE754 binary32");

[[noreturn]] void fail(Error code, const char* message) {
    throw FreeTypeFontError(code, message);
}
float rounded(float value) {
    volatile float stored = value;
    return stored;
}
float coverage(unsigned char value) {
    return rounded(static_cast<float>(value) / 255.0f);
}
unsigned char truncate_byte(float value) {
    if (!std::isfinite(value) || value < 0.0f || value >= 256.0f)
        fail(Error::invalid_request, "FreeType pixel intermediate outside byte truncation domain");
    return static_cast<unsigned char>(value);
}
std::array<unsigned char, 3> rgb(std::uint32_t color) {
    return {static_cast<unsigned char>(color >> 16),
            static_cast<unsigned char>(color >> 8), static_cast<unsigned char>(color)};
}
std::size_t bitmap_stride(const FreeTypeBitmapView& bitmap) {
    if (!bitmap.width || !bitmap.rows || !bitmap.pitch || !bitmap.bytes.data())
        fail(Error::invalid_request, "FreeType bitmap extent/pitch must be nonzero");
    // Widen before negation, including INT_MIN. The view starts at allocation-low.
    const auto pitch = std::int64_t(bitmap.pitch);
    const auto stride = std::uint64_t(pitch < 0 ? -pitch : pitch);
    const auto rows = std::uint64_t(bitmap.rows) - 1;
    const auto row_bytes = std::uint64_t(bitmap.width);
    if (stride < row_bytes)
        fail(Error::invalid_request, "FreeType bitmap pitch is smaller than a row");
    if (rows && stride > (std::numeric_limits<std::uint64_t>::max() - row_bytes) / rows)
        fail(Error::invalid_request, "FreeType bitmap row extent overflows");
    const auto extent = rows * stride + row_bytes;
    if (extent > bitmap.bytes.size()
        || extent > std::uint64_t(std::numeric_limits<std::ptrdiff_t>::max()))
        fail(Error::invalid_request, "FreeType bitmap row extent exceeds owned bytes");
    return static_cast<std::size_t>(stride);
}
} // namespace

RgbaImage freetype_bitmap_rgba(const FreeTypeBitmapView& bitmap, const FontStyle& style,
                             ImageLimits limits, std::size_t max_shadow_workspace_bytes,
                             std::size_t max_neighborhood_visits) {
    if (style.outline > 64 || style.shadow > 64)
        fail(Error::invalid_request, "FreeType outline/shadow exceed project bounds");
    if (style.color > 0xffffff || style.outline_color > 0xffffff || style.shadow_color > 0xffffff)
        fail(Error::invalid_request, "FreeType color is outside RGB24");
    if (style.flags & ~3u)
        fail(Error::unsupported_style, "FreeType decoration flags are unsupported");
    if (!style.outline && !style.shadow)
        return freetype_bitmap_rgba(bitmap, style.color, limits);
    if (bitmap.mode != FreeTypeBitmapMode::grayscale || bitmap.num_grays != 256)
        fail(Error::unsupported_font, "FreeType effects require 256-level grayscale");
    if (std::fegetround() != FE_TONEAREST)
        fail(Error::invalid_request, "FreeType effects require FE_TONEAREST");
    if (!limits.max_dimension || !limits.max_rgba_bytes)
        fail(Error::invalid_request, "FreeType bitmap limits must be nonzero");
    if (bitmap.bytes.size() > limits.max_file_bytes)
        fail(Error::budget_exceeded, "FreeType bitmap input byte budget exceeded");
    const auto stride = bitmap_stride(bitmap);

    const auto radius = std::int64_t(style.outline);
    const auto shift = std::uint64_t(style.shadow);
    const auto extra = 2 * std::uint64_t(style.outline) + shift;
    const auto width = std::uint64_t(bitmap.width) + extra;
    const auto height = std::uint64_t(bitmap.rows) + extra;
    if (width > limits.max_dimension || height > limits.max_dimension
        || width > std::numeric_limits<unsigned>::max() || height > std::numeric_limits<unsigned>::max())
        fail(Error::budget_exceeded, "FreeType expanded bitmap dimensions exceeded");
    if (width > std::numeric_limits<std::size_t>::max() / height)
        fail(Error::budget_exceeded, "FreeType expanded bitmap pixel count overflows");
    const auto pixels = static_cast<std::size_t>(width * height);
    RgbaImage result;
    if (pixels > limits.max_rgba_bytes / 4 || pixels > result.pixels.max_size() / 4)
        fail(Error::budget_exceeded, "FreeType expanded bitmap RGBA budget exceeded");
    const auto bytes = pixels * 4;
    if (shift && bytes > max_shadow_workspace_bytes)
        fail(Error::budget_exceeded, "FreeType shadow workspace budget exceeded");
    const auto side = 2 * std::size_t(style.outline) + 1;
    if (radius && pixels > max_neighborhood_visits / (side * side))
        fail(Error::budget_exceeded, "FreeType outline neighborhood budget exceeded");

    result.width = static_cast<unsigned>(width);
    result.height = static_cast<unsigned>(height);
    result.pixels.resize(bytes);
    const auto foreground = rgb(style.color);
    const auto outline = rgb(style.outline_color);
    const auto shadow = rgb(style.shadow_color);
    const auto sample = [&](std::int64_t x, std::int64_t y) -> unsigned char {
        x -= radius; y -= radius;
        if (x < 0 || y < 0 || x >= bitmap.width || y >= bitmap.rows) return 0;
        const auto physical_y = bitmap.pitch < 0 ? std::uint64_t(bitmap.rows) - 1 - y
                                                : std::uint64_t(y);
        const auto offset = static_cast<std::size_t>(physical_y) * stride + static_cast<std::size_t>(x);
        return static_cast<unsigned char>(bitmap.bytes[offset]);
    };
    for (std::int64_t y = 0; y < static_cast<std::int64_t>(height); ++y) {
        for (std::int64_t x = 0; x < static_cast<std::int64_t>(width); ++x) {
            auto* dest = &result.pixels[static_cast<std::size_t>(y * width + x) * 4];
            const auto q = sample(x, y);
            if (!radius || q == 255) {
                std::copy(foreground.begin(), foreground.end(), dest);
                dest[3] = q;
            } else if (q) {
                const float a = coverage(q), k = rounded(1.0f - a);
                for (std::size_t c = 0; c < 3; ++c)
                    dest[c] = truncate_byte(std::fma(static_cast<float>(outline[c]), k,
                                                   rounded(a * foreground[c])));
                dest[3] = 255;
            } else {
                float maximum = 0.0f;
                for (auto dy = -radius; dy <= radius; ++dy)
                    for (auto dx = -radius; dx <= radius; ++dx)
                        maximum = std::max(maximum, coverage(sample(x + dx, y + dy)));
                std::copy(outline.begin(), outline.end(), dest);
                dest[3] = truncate_byte(rounded(255.0f * maximum));
            }
        }
    }
    if (shift) {
        // Freeze the completed outline surface: shadows cannot project themselves.
        const auto base = result.pixels;
        for (std::uint64_t y = shift; y < height; ++y) {
            for (std::uint64_t x = shift; x < width; ++x) {
                const auto source = static_cast<std::size_t>((y - shift) * width + x - shift) * 4;
                const auto target = static_cast<std::size_t>(y * width + x) * 4;
                if (!base[source + 3] || base[target + 3] == 255) continue;
                const float as = coverage(base[source + 3]), ad = coverage(base[target + 3]);
                const float k = rounded(1.0f - ad), anew = std::fma(as, k, ad);
                for (std::size_t c = 0; c < 3; ++c) {
                    const float numerator = std::fma(rounded(as * shadow[c]), k,
                                                     rounded(ad * base[target + c]));
                    result.pixels[target + c] = truncate_byte(rounded(numerator / anew));
                }
                result.pixels[target + 3] = truncate_byte(rounded(anew * 255.0f));
            }
        }
    }
    return result;
}
} // namespace selenis
