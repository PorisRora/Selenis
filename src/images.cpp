// SPDX-License-Identifier: GPL-3.0-or-later
#include "game_png.hpp"
#include "gray_png_metadata.hpp"
#include "lodepng.h"
#ifdef SELENIS_PNG_SYSTEM_ZLIB
#include <zlib.h>
#endif
#ifdef SELENIS_PNG_LIBDEFLATE
#include <libdeflate.h>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>

namespace selenis {
namespace {

class PngState {
public:
    LodePNGState value;
    PngState() { lodepng_state_init(&value); }
    ~PngState() { lodepng_state_cleanup(&value); }
    PngState(const PngState&) = delete;
    PngState& operator=(const PngState&) = delete;
};

std::size_t add(std::size_t a, std::size_t b) {
    if (b > std::numeric_limits<std::size_t>::max() - a)
        throw std::length_error("PNG size addition overflow");
    return a + b;
}

std::size_t multiply(std::size_t a, std::size_t b) {
    if (a && b > std::numeric_limits<std::size_t>::max() / a)
        throw std::length_error("PNG size multiplication overflow");
    return a * b;
}

void checked(unsigned error) {
    if (!error) return;
    if (error == 83) throw std::bad_alloc();
    const auto message = std::string("PNG pixels: ") + lodepng_error_text(error);
    if (error == 92 || error == 95 || error == 109 || error == 113) throw std::length_error(message);
    throw std::invalid_argument(message);
}

enum class PngProfilePolicy { strict, game_asset };

struct Layout {
    unsigned width = 0, height = 0, depth = 0, bpp = 0;
    LodePNGColorType color = LCT_RGBA;
    std::size_t pixel_count = 0, rgba_bytes = 0, filtered_bytes = 0;
    std::size_t exif_bytes = 0;
    bool icc = false;
    std::size_t discarded_profile_offset = 0, discarded_profile_size = 0;
};

std::size_t big_endian_u32(const unsigned char* bytes) {
    return (std::size_t(bytes[0]) << 24) | (std::size_t(bytes[1]) << 16)
        | (std::size_t(bytes[2]) << 8) | bytes[3];
}

void validate_icc_envelope(const LodePNGInfo& info, const Layout& layout, ImageLimits limits,
                           PngProfilePolicy policy) {
    if (bool(info.iccp_defined) != layout.icc)
        throw std::runtime_error("PNG codec returned inconsistent ICC metadata");
    if (!layout.icc) return;
    const auto* profile = info.iccp_profile;
    const std::size_t size = info.iccp_profile_size;
    if (size > limits.max_icc_bytes) throw std::length_error("PNG inflated ICC profile exceeds byte limit");
    if (!profile || size < 132 || big_endian_u32(profile) != size
        || std::string_view(reinterpret_cast<const char*>(profile + 36), 4) != "acsp")
        throw std::invalid_argument("invalid PNG ICC profile header or declared length");
    const auto color = std::string_view(reinterpret_cast<const char*>(profile + 16), 4);
    const bool grey = layout.color == LCT_GREY || layout.color == LCT_GREY_ALPHA;
    // The output retains raw samples. Game assets can carry a valid profile
    // envelope for the other sample space, so still validate the tag table.
    const bool known_sample_space = color == "GRAY" || color == "RGB ";
    if (color != (grey ? "GRAY" : "RGB ")
        && (policy == PngProfilePolicy::strict || !known_sample_space))
        throw std::invalid_argument("PNG ICC color space does not match image samples");
    const auto count = big_endian_u32(profile + 128);
    if (count > (size - 132) / 12)
        throw std::invalid_argument("PNG ICC tag table exceeds profile");
    const auto table_end = 132 + count * 12;
    for (std::size_t i = 0; i < count; ++i) {
        const auto* tag = profile + 132 + i * 12;
        const auto offset = big_endian_u32(tag + 4);
        const auto length = big_endian_u32(tag + 8);
        if (offset % 4 || offset < table_end || offset > size || length > size - offset)
            throw std::invalid_argument("PNG ICC tag range exceeds profile or overlaps header");
    }
    // Profile metadata is checked and owned by the codec; output keeps sample values.
}

std::size_t filtered_size(unsigned w, unsigned h, unsigned bpp, bool interlace) {
    if (!interlace) return multiply(add(add(multiply(w, bpp), 7) / 8, 1), h);
    constexpr unsigned start_x[] = {0, 4, 0, 2, 0, 1, 0};
    constexpr unsigned start_y[] = {0, 0, 4, 0, 2, 0, 1};
    constexpr unsigned step_x[] = {8, 8, 4, 4, 2, 2, 1};
    constexpr unsigned step_y[] = {8, 8, 8, 4, 4, 2, 2};
    std::size_t filtered = 0, padded = 0, packed = 0;
    for (unsigned pass = 0; pass < 7; ++pass) {
        const std::size_t pw = w <= start_x[pass] ? 0 :
            1 + (static_cast<std::size_t>(w) - 1 - start_x[pass]) / step_x[pass];
        const std::size_t ph = h <= start_y[pass] ? 0 :
            1 + (static_cast<std::size_t>(h) - 1 - start_y[pass]) / step_y[pass];
        if (!pw || !ph) continue;
        const auto row_bits = add(multiply(pw, bpp), 7);
        const auto pass_bits = add(multiply(multiply(pw, ph), bpp), 7);
        const auto row_bytes = row_bits / 8;
        const auto pass_filtered = multiply(add(row_bytes, 1), ph);
        // The fixed codec's Adam7 helper uses unsigned intermediates here.
        const auto unsigned_max = std::numeric_limits<unsigned>::max();
        if (row_bits > unsigned_max || pass_bits > unsigned_max || pass_filtered > unsigned_max)
            throw std::length_error("PNG Adam7 codec intermediate limit exceeded");
        filtered = add(filtered, pass_filtered);
        padded = add(padded, multiply(row_bytes, ph));
        packed = add(packed, pass_bits / 8);
    }
    return filtered;
}

Layout inspect(std::string_view bytes, ImageLimits limits, PngState& state, PngProfilePolicy policy) {
    if (!limits.max_file_bytes || !limits.max_dimension || !limits.max_rgba_bytes || !limits.max_chunks
        || !limits.max_icc_bytes)
        throw std::invalid_argument("PNG image limits must be positive");
    if (bytes.size() > limits.max_file_bytes)
        throw std::length_error("PNG file byte limit exceeded");
    const auto* input = reinterpret_cast<const unsigned char*>(bytes.data());
    Layout result;
    checked(lodepng_inspect(&result.width, &result.height, &state.value, input, bytes.size()));
    if (result.width > 0x7fffffffu || result.height > 0x7fffffffu)
        throw std::invalid_argument("PNG dimensions exceed the format limit");
    if (result.width > limits.max_dimension || result.height > limits.max_dimension)
        throw std::length_error("PNG dimension limit exceeded");
    result.depth = state.value.info_png.color.bitdepth;
    result.color = state.value.info_png.color.colortype;
    result.bpp = lodepng_get_bpp(&state.value.info_png.color);
    result.pixel_count = multiply(result.width, result.height);
    result.rgba_bytes = multiply(result.pixel_count, 4);
    if (result.rgba_bytes > limits.max_rgba_bytes)
        throw std::length_error("PNG RGBA byte limit exceeded");
    // Check native, RGBA and codec bit-pointer calculations before any image allocation.
    add(multiply(result.pixel_count, result.bpp), 7);
    multiply(result.pixel_count, 32);
    multiply(result.pixel_count, 8);
    multiply(add(add(multiply(result.width, result.bpp), 7) / 8, 5), result.height);
    result.filtered_bytes = filtered_size(result.width, result.height, result.bpp,
        state.value.info_png.interlace_method != 0);

    std::size_t offset = 8, chunks = 0, palette_size = 0, idat_bytes = 0;
    bool palette = false, transparency = false, idat = false, idat_ended = false, srgb = false;
    while (offset < bytes.size()) {
        if (chunks == limits.max_chunks) throw std::length_error("PNG chunk count limit exceeded");
        ++chunks;
        if (bytes.size() - offset < 12) throw std::invalid_argument("truncated PNG chunk header");
        const auto* chunk = input + offset;
        const std::size_t size = lodepng_chunk_length(chunk);
        if (size > 0x7fffffffu || size > bytes.size() - offset - 12)
            throw std::invalid_argument("PNG chunk exceeds input or format bounds");
        for (unsigned i = 4; i < 8; ++i) {
            const unsigned c = chunk[i];
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')))
                throw std::invalid_argument("PNG chunk type requires ASCII letters");
        }
        if (chunk[6] >= 'a' && chunk[6] <= 'z')
            throw std::invalid_argument("PNG chunk reserved bit must be zero");
        const auto is = [chunk](const char* type) { return lodepng_chunk_type_equals(chunk, type) != 0; };
        // lodepng_inspect already checked IHDR before admitting dimensions.
        const bool crc_matches = offset == 8 || !lodepng_chunk_check_crc(chunk);
        if (!crc_matches
            && (policy == PngProfilePolicy::strict || !is("iCCP")))
            throw std::invalid_argument("PNG chunk CRC mismatch");
        if (offset == 8) {
            if (!is("IHDR") || size != 13) throw std::invalid_argument("PNG requires one leading IHDR");
        } else if (is("IHDR")) {
            throw std::invalid_argument("duplicate PNG IHDR");
        } else if (is("IDAT")) {
            if (idat_ended) throw std::invalid_argument("PNG IDAT chunks must be consecutive");
            if (result.color == LCT_PALETTE && !palette)
                throw std::invalid_argument("indexed PNG requires PLTE before IDAT");
            idat = true;
            idat_bytes = add(idat_bytes, size);
        } else {
            if (idat) idat_ended = true;
            if (is("PLTE")) {
                if (palette || transparency || idat || result.color == LCT_GREY || result.color == LCT_GREY_ALPHA
                    || !size || size % 3 || size > 768)
                    throw std::invalid_argument("invalid PNG PLTE size, color or order");
                palette_size = size / 3;
                if (result.color == LCT_PALETTE && palette_size > (1u << result.depth))
                    throw std::invalid_argument("PNG palette exceeds index bit depth");
                palette = true;
            } else if (is("tRNS")) {
                if (transparency || idat || result.color == LCT_RGBA || result.color == LCT_GREY_ALPHA)
                    throw std::invalid_argument("invalid PNG tRNS color or order");
                if (result.color == LCT_PALETTE) {
                    if (!palette || !size || size > palette_size)
                        throw std::invalid_argument("PNG tRNS exceeds or precedes palette");
                } else {
                    if (size != (result.color == LCT_GREY ? 2u : 6u))
                        throw std::invalid_argument("invalid PNG transparent sample size");
                    const auto max_sample = (1u << result.depth) - 1;
                    for (std::size_t i = 0; i < size; i += 2) {
                        const unsigned sample = unsigned(chunk[8 + i]) * 256u + chunk[9 + i];
                        if (sample > max_sample) throw std::invalid_argument("PNG transparent sample exceeds bit depth");
                    }
                }
                transparency = true;
            } else if (is("IEND")) {
                if (size || !idat || !idat_bytes)
                    throw std::invalid_argument("PNG requires IDAT and a final empty IEND");
                return result;
            } else if (is("eXIf")) {
                // The decoder retains at most one Exif payload while decoding.
                if (size > result.exif_bytes) result.exif_bytes = size;
            } else if (is("iCCP")) {
                if (crc_matches && (result.icc || srgb || palette || idat))
                    throw std::invalid_argument("invalid PNG iCCP duplication, color metadata or order");
                std::size_t name = 0;
                while (name < size && chunk[8 + name] != 0) ++name;
                if (!name || name > 79 || size - name < 3 || chunk[9 + name] != 0)
                    throw std::invalid_argument("invalid PNG iCCP name or compression method");
                for (std::size_t i = 0; i < name; ++i) {
                    const auto value = chunk[8 + i];
                    if (value < 32 || (value > 126 && value < 161)
                        || (value == 32 && (!i || i + 1 == name || chunk[7 + i] == 32)))
                        throw std::invalid_argument("invalid PNG iCCP profile name character");
                }
                if (size - name - 2 > limits.max_icc_bytes)
                    throw std::length_error("PNG compressed ICC profile exceeds byte limit");
                if (crc_matches) {
                    result.icc = true;
                } else {
                    // Some game files have a corrupt profile in addition to a
                    // valid one. Remove the corrupt chunk before the codec reads it.
                    if (result.discarded_profile_size)
                        throw std::invalid_argument("duplicate invalid PNG ICC profiles");
                    result.discarded_profile_offset = offset;
                    result.discarded_profile_size = size + 12;
                }
            } else if (is("sRGB")) {
                if (result.icc)
                    throw std::invalid_argument("PNG iCCP conflicts with sRGB metadata");
                srgb = true;
            } else if (is("acTL") || is("fcTL") || is("fdAT")) {
                throw std::invalid_argument("PNG APNG animation is unsupported");
            } else if (!lodepng_chunk_ancillary(chunk)) {
                throw std::invalid_argument("unknown critical PNG chunk");
            }
        }
        offset += size + 12;
    }
    throw std::invalid_argument("PNG is missing final IEND");
}

void admit_preparation(std::string_view bytes, const Layout& layout, ImageLimits limits) {
    if (!limits.max_preparation_bytes) return;
    std::size_t used = 0;
    const auto charge = [&](std::size_t size) {
        if (size > limits.max_preparation_bytes - used)
            throw std::length_error("PNG preparation byte limit exceeded before decoding");
        used += size;
    };
    charge(bytes.size()); // Caller-owned encoded input remains alive.
    const auto decode_size = bytes.size() - layout.discarded_profile_size;
    charge(decode_size); // The pinned decoder allocates IDAT storage at insize.
    if (layout.discarded_profile_size) charge(decode_size); // Rebuilt input remains alive during decode.
    charge(layout.exif_bytes);
    // ucvector grows by at most 1.5x a requested size. A realloc can retain its
    // previous block too. Before detecting malformed output, a stored block
    // can add 65535 bytes; Huffman decoding also reserves 260 bytes. Three
    // times this extent bounds both allocations during growth, including errors.
    constexpr std::size_t inflate_slack = 65535 + 260;
    charge(multiply(add(layout.filtered_bytes, inflate_slack), 3));
    charge(add(multiply(layout.pixel_count, layout.bpp), 7) / 8); // Native samples, including RGBA16.
    charge(layout.rgba_bytes);
    if (layout.icc)
        charge(multiply(add(limits.max_icc_bytes, inflate_slack), 3));
    // Pinned DEFLATE tables use 9 root bits and at most 15 code bits. Three
    // trees can coexist while constructing dynamic literal/distance tables;
    // include their code arrays/work arrays, both palettes and the ICC name.
    constexpr std::size_t tree_entries = 512 + 512 * 64;
    constexpr std::size_t decoder_fixed =
        3 * tree_entries * (sizeof(unsigned char) + sizeof(unsigned short))
        + (4 * (288 + 32 + 19) + 512 + 2 * 16) * sizeof(unsigned)
        + 2 * 1024 + 80 + sizeof(LodePNGState);
    charge(decoder_fixed);
}

void validate_palette_indices(const unsigned char* pixels, const Layout& layout, std::size_t palette_size) {
    if (layout.color != LCT_PALETTE) return;
    const unsigned mask = (1u << layout.depth) - 1;
    for (std::size_t i = 0, bit = 0; i < layout.pixel_count; ++i, bit += layout.depth) {
        const unsigned index = (pixels[bit / 8] >> (8 - layout.depth - bit % 8)) & mask;
        if (index >= palette_size) throw std::invalid_argument("PNG pixel index exceeds palette");
    }
}

template<unsigned SamplesPerByte, class Expand>
void write_palette_blocks(RgbaPixels& output, const unsigned char* packed,
                          std::size_t count, Expand expand) {
    constexpr std::size_t block_pixels = 4096;
    if (count <= block_pixels) {
        output.resize(count * 4);
        expand(output.data(), packed, count);
        return;
    }
    // Store complete blocks into the already reserved vector. The scratch
    // block is overwritten before use, and no second full image is retained.
    std::array<unsigned char, block_pixels * 4> bytes;
    while (count) {
        const auto pixels = std::min(count, block_pixels);
        expand(bytes.data(), packed, pixels);
        output.insert(output.end(), bytes.data(), bytes.data() + pixels * 4);
        packed += pixels / SamplesPerByte;
        count -= pixels;
    }
}

template<unsigned Depth>
void expand_packed_palette(RgbaPixels& output, const unsigned char* packed,
                           std::size_t count, const LodePNGColorMode& colors) {
    constexpr unsigned samples_per_byte = 8 / Depth;
    constexpr unsigned index_mask = (1U << Depth) - 1;
    constexpr unsigned rgba_bytes = samples_per_byte * 4;
    using Pixels = std::array<unsigned char, rgba_bytes>;
    std::array<Pixels, 256> rgba{};
    std::array<unsigned char, 256> invalid{};
    for (unsigned byte = 0; byte < rgba.size(); ++byte) {
        for (unsigned slot = 0; slot < samples_per_byte; ++slot) {
            const auto index = (byte >> (8 - Depth * (slot + 1))) & index_mask;
            if (index < colors.palettesize) {
                std::memcpy(rgba[byte].data() + slot * 4, colors.palette + index * 4, 4);
            } else {
                invalid[byte] |= static_cast<unsigned char>(1U << slot);
            }
        }
    }
    write_palette_blocks<samples_per_byte>(output, packed, count,
        [&](unsigned char* out, const unsigned char* input, std::size_t pixels) {
            while (pixels >= samples_per_byte) {
                const auto byte = *input++;
                if (invalid[byte]) throw std::invalid_argument("PNG pixel index exceeds palette");
                std::memcpy(out, rgba[byte].data(), rgba_bytes);
                out += rgba_bytes;
                pixels -= samples_per_byte;
            }
            if (pixels) {
                // The last byte can contain bits beyond the last pixel.
                const auto byte = *input;
                if (invalid[byte] & ((1U << pixels) - 1))
                    throw std::invalid_argument("PNG pixel index exceeds palette");
                std::memcpy(out, rgba[byte].data(), pixels * 4);
            }
        });
}

void expand_palette(RgbaPixels& output, const unsigned char* packed,
                    const Layout& layout, const LodePNGColorMode& colors) {
    switch (layout.depth) {
    case 1: return expand_packed_palette<1>(output, packed, layout.pixel_count, colors);
    case 2: return expand_packed_palette<2>(output, packed, layout.pixel_count, colors);
    case 4: return expand_packed_palette<4>(output, packed, layout.pixel_count, colors);
    default:
        // The header validator admits only 1-, 2-, 4- and 8-bit palettes.
        write_palette_blocks<1>(output, packed, layout.pixel_count,
            [&](unsigned char* out, const unsigned char* input, std::size_t pixels) {
                for (std::size_t i = 0; i < pixels; ++i) {
                    const auto index = input[i];
                    if (index >= colors.palettesize) throw std::invalid_argument("PNG pixel index exceeds palette");
                    std::memcpy(out + i * 4, colors.palette + index * 4, 4);
                }
            });
    }
}


#ifdef SELENIS_PNG_LIBDEFLATE
unsigned inflate_exact_png_stream(unsigned char** output, std::size_t* size, const unsigned char* input,
                                  std::size_t input_size, const LodePNGDecompressSettings* settings) {
    const auto capacity = settings->max_output_size;
    // Use the same size domain as the system-zlib path. The caller has already
    // admitted these exact filtered scanlines against the image budget.
    constexpr auto max_stream = std::numeric_limits<unsigned>::max();
    if (*output || *size || !capacity || capacity > max_stream || input_size > max_stream) return 1;
    std::unique_ptr<unsigned char, decltype(&std::free)> bytes(
        static_cast<unsigned char*>(std::malloc(capacity)), &std::free);
    if (!bytes) return 83;
    auto* decoder = libdeflate_alloc_decompressor();
    if (!decoder) return 1;
    std::size_t consumed = 0, produced = 0;
    const auto result = libdeflate_zlib_decompress_ex(decoder, input, input_size, bytes.get(), capacity,
                                                      &consumed, &produced);
    libdeflate_free_decompressor(decoder);
    if (result != LIBDEFLATE_SUCCESS || consumed != input_size || produced != capacity) return 1;
    *output = bytes.release();
    *size = produced;
    return 0;
}
#endif

#ifdef SELENIS_PNG_SYSTEM_ZLIB
unsigned inflate_png_scanlines(unsigned char** output, std::size_t* size, const unsigned char* input,
                               std::size_t input_size, const LodePNGDecompressSettings* settings) {
    const auto capacity = settings->max_output_size;
    const auto max_zlib = std::numeric_limits<uInt>::max();
    if (!*output && !*size && capacity && capacity <= max_zlib && input_size <= max_zlib) {
        auto* bytes = static_cast<unsigned char*>(std::malloc(capacity));
        if (!bytes) return 83;
        z_stream stream{};
        if (inflateInit(&stream) == Z_OK) {
            stream.next_in = const_cast<Bytef*>(input);
            stream.avail_in = static_cast<uInt>(input_size);
            stream.next_out = bytes;
            stream.avail_out = static_cast<uInt>(capacity);
            const auto status = inflate(&stream, Z_FINISH);
            const bool complete = status == Z_STREAM_END && stream.avail_in == 0 && stream.total_out == capacity;
            inflateEnd(&stream);
            if (complete) {
                *output = bytes;
                *size = capacity;
                return 0;
            }
        }
        std::free(bytes);
    }
    // On failure the pinned decoder will retry with its normal error mapping.
    return 1;
}
#endif

struct DirectRgbaRows {
    std::vector<unsigned char>& pixels;
    std::size_t limit;

    static unsigned char* append(void* context, const unsigned char* bytes, std::size_t count) noexcept {
        auto& sink = *static_cast<DirectRgbaRows*>(context);
        const auto offset = sink.pixels.size();
        if (count > sink.limit - offset) return nullptr;
        try {
            // Reserve once so the preceding decoded row stays valid. insert
            // starts the lifetime of the bytes before the codec reverses its filter.
            if (!offset) sink.pixels.reserve(sink.limit);
            sink.pixels.insert(sink.pixels.end(), bytes, bytes + count);
            return sink.pixels.data() + offset;
        } catch (const std::bad_alloc&) {
            return nullptr;
        } catch (const std::length_error&) {
            return nullptr;
        }
    }
};

RgbaImage decode_png(std::string_view bytes, ImageLimits limits, PngProfilePolicy policy) {
    PngState state;
    const auto layout = inspect(bytes, limits, state, policy);
    admit_preparation(bytes, layout, limits);
    std::unique_ptr<char[]> filtered_input;
    if (layout.discarded_profile_size) {
        const auto size = bytes.size() - layout.discarded_profile_size;
        const auto offset = layout.discarded_profile_offset;
        const auto tail = bytes.substr(offset + layout.discarded_profile_size);
        filtered_input.reset(new char[size]);
        bytes.copy(filtered_input.get(), offset);
        tail.copy(filtered_input.get() + offset, tail.size());
        bytes = std::string_view(filtered_input.get(), size);
    }
    state.value.decoder.read_text_chunks = 0;
    state.value.decoder.remember_unknown_chunks = 0;
    state.value.decoder.ignore_crc = 1; // Chunk CRC policy was applied by inspect().
    state.value.decoder.ignore_critical = 0;
    state.value.decoder.ignore_end = 0;
    state.value.decoder.color_convert = 0;
    state.value.decoder.max_icc_size = limits.max_icc_bytes;
    state.value.decoder.zlibsettings.max_output_size = layout.filtered_bytes;
#ifdef SELENIS_PNG_SYSTEM_ZLIB
    // The callback is for a fixed-size pixel stream; ICC has a separate
    // bounded and independently validated metadata envelope.
    if (!layout.icc) state.value.decoder.zlibsettings.custom_zlib = inflate_png_scanlines;
#endif
#ifdef SELENIS_PNG_LIBDEFLATE
    // A discarded game profile still follows the existing iCCP recovery path.
    if (!layout.icc && !layout.discarded_profile_size)
        state.value.decoder.zlibsettings.custom_zlib = inflate_exact_png_stream;
#endif
    unsigned char* raw = nullptr;
    unsigned width = 0, height = 0;
    RgbaImage image;
    DirectRgbaRows rows{image.pixels.vector(), layout.rgba_bytes};
    const bool direct = layout.color == LCT_RGBA && layout.depth == 8
        && !layout.icc && !state.value.info_png.interlace_method;
    const auto decode = [&] {
        const auto* input = reinterpret_cast<const unsigned char*>(bytes.data());
        if (direct) return lodepng_decode_rgba8_rows(&width, &height, &state.value, input, bytes.size(),
                                                     DirectRgbaRows::append, &rows);
        return lodepng_decode(&raw, &width, &height, &state.value, input, bytes.size());
    };
    auto error = decode();
#if defined(SELENIS_PNG_SYSTEM_ZLIB) || defined(SELENIS_PNG_LIBDEFLATE)
    // LodePNG reports callback rejection as 110. Retrying without the
    // callback keeps its previous decisions and error categories for these
    // uncommon streams and never retains two decode buffers at once.
    if (error == 110 && state.value.decoder.zlibsettings.custom_zlib) {
        std::free(raw);
        raw = nullptr;
        state.value.decoder.zlibsettings.custom_zlib = nullptr;
        error = decode();
    }
#endif
    std::unique_ptr<unsigned char, decltype(&std::free)> owned(raw, &std::free);
    checked(error);
    if ((direct ? rows.pixels.size() != layout.rgba_bytes : !raw) || width != layout.width || height != layout.height)
        throw std::runtime_error("PNG codec returned inconsistent pixels or dimensions");
    validate_icc_envelope(state.value.info_png, layout, limits, policy);
    image.width = width;
    image.height = height;
    if (direct) return image; // RGBA8 sources do not carry opaque-gray8 mask metadata.
    const auto& colors = state.value.info_png.color;
    // Use the small-image converter when expanding the lookup table would
    // take more work than reading the pixels.
    const bool lookup_palette = layout.color == LCT_PALETTE
        && (layout.depth == 8 || layout.pixel_count >= 256 * (8 / layout.depth));
    if (!lookup_palette) validate_palette_indices(raw, layout, colors.palettesize);
    try {
        if (lookup_palette) image.pixels.reserve(layout.rgba_bytes);
        else image.pixels.resize(layout.rgba_bytes);
    } catch (...) {
        // A malformed palette was rejected before the output allocation.
        if (lookup_palette) validate_palette_indices(raw, layout, colors.palettesize);
        throw;
    }
    if (lookup_palette) {
        expand_palette(image.pixels, raw, layout, colors);
    } else {
        LodePNGColorMode rgba;
        lodepng_color_mode_init(&rgba);
        rgba.colortype = LCT_RGBA;
        rgba.bitdepth = 8;
        checked(lodepng_convert(image.pixels.data(), raw, &rgba, &colors, width, height));
    }
    image.opaque_gray8_source=detail::opaque_gray8_png(bytes);
    return image;
}

} // namespace

RgbaImage decode_png_rgba(std::string_view bytes, ImageLimits limits) {
    return decode_png(bytes, limits, PngProfilePolicy::strict);
}

RgbaImage detail::decode_game_png(std::string_view bytes, ImageLimits limits) {
    return decode_png(bytes, limits, PngProfilePolicy::game_asset);
}

void edit_rgba_rows(MutableRgbaPixels pixels, ImagePixelOperation operation,
                    std::array<unsigned char, 4> color, ImageLimits limits) {
    switch (operation) {
    case ImagePixelOperation::negative: case ImagePixelOperation::gray:
    case ImagePixelOperation::sepia: case ImagePixelOperation::add:
    case ImagePixelOperation::multiply: break;
    default: throw std::invalid_argument("unknown source pixel operation");
    }
    if (!limits.max_dimension || !limits.max_rgba_bytes)
        throw std::invalid_argument("source edit pixel limits must be positive");
    if (!pixels.data || !pixels.width || !pixels.height)
        throw std::invalid_argument("source edit rows are empty");
    if (pixels.width > limits.max_dimension || pixels.height > limits.max_dimension)
        throw std::length_error("source edit dimensions exceed the pixel limit");
    const auto logical_row = multiply(pixels.width, 4);
    if (pixels.row_bytes < logical_row)
        throw std::invalid_argument("source edit row stride is too short");
    const auto required = add(multiply(std::size_t(pixels.height) - 1, pixels.row_bytes), logical_row);
    if (pixels.size < required)
        throw std::invalid_argument("source edit row storage is too short");
    if (pixels.size > limits.max_rgba_bytes)
        throw std::length_error("source edit storage exceeds the pixel limit");
    for (unsigned y = 0; y < pixels.height; ++y) {
        auto* row = pixels.data + std::size_t(y) * pixels.row_bytes;
        for (unsigned x = 0; x < pixels.width; ++x) {
            auto* pixel = row + std::size_t(x) * 4;
            switch (operation) {
            case ImagePixelOperation::negative:
                for (unsigned c = 0; c < 3; ++c) pixel[c] = static_cast<unsigned char>(~pixel[c]);
                break;
            case ImagePixelOperation::gray: case ImagePixelOperation::sepia: {
                // Native f32 constants and instruction order: rounded G term,
                // fused R addition, then fused B addition (731498..7314cc).
                float luma = float(pixel[1]) * 0x1.2c5846p-1f;
                luma = std::fma(float(pixel[0]), 0x1.3215fcp-2f, luma);
                luma = std::fma(float(pixel[2]), 0x1.d4e6e2p-4f, luma);
                if (operation == ImagePixelOperation::gray) {
                    const auto value = static_cast<unsigned char>(static_cast<unsigned>(luma));
                    pixel[0] = pixel[1] = pixel[2] = value;
                } else {
                    // FCVTZS precedes the unsigned shift; alpha is untouched.
                    pixel[0] = static_cast<unsigned char>(static_cast<unsigned>(luma * 240.0f) >> 8);
                    pixel[1] = static_cast<unsigned char>(static_cast<unsigned>(luma * 200.0f) >> 8);
                    pixel[2] = static_cast<unsigned char>(static_cast<unsigned>(luma * 145.0f) >> 8);
                }
                break;
            }
            case ImagePixelOperation::add:
                for (unsigned c = 0; c < 4; ++c)
                    pixel[c] = static_cast<unsigned char>(std::min(unsigned(pixel[c]) + unsigned(color[c]), 255u));
                break;
            case ImagePixelOperation::multiply:
                for (unsigned c = 0; c < 3; ++c)
                    pixel[c] = static_cast<unsigned char>((unsigned(pixel[c]) * unsigned(color[c])) >> 8);
                break;
            }
        }
    }
}

} // namespace selenis
