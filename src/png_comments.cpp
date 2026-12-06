// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/png_comments.hpp"
#include "lodepng.h"
#include <cstring>
#include <stdexcept>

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
void checked(unsigned error) {
    if (error) throw std::invalid_argument(std::string("PNG inspection: ") + lodepng_error_text(error));
}
}
const char* png_comment_backend_version() noexcept { return LODEPNG_VERSION_STRING; }
PngComments read_png_comments(std::string_view bytes, PngCommentLimits limits) {
    if (!limits.file_bytes || !limits.comments || !limits.text_bytes || !limits.value_bytes || !limits.chunks)
        throw std::invalid_argument("PNG comment limits must be positive");
    if (bytes.size() > limits.file_bytes) throw std::length_error("PNG comment file byte limit exceeded");
    const auto* input = reinterpret_cast<const unsigned char*>(bytes.data());
    PngState state;
    unsigned width = 0, height = 0;
    checked(lodepng_inspect(&width, &height, &state.value, input, bytes.size()));
    PngComments result;
    std::size_t offset = 8, chunks = 0, comments = 0, text_bytes = 0;
    bool image_data = false;
    while (offset < bytes.size()) {
        if (++chunks > limits.chunks) throw std::length_error("PNG chunk count limit exceeded");
        if (bytes.size() - offset < 12) throw std::invalid_argument("truncated PNG chunk header");
        const auto* chunk = input + offset;
        const std::size_t length = lodepng_chunk_length(chunk);
        if (length > bytes.size() - offset - 12) throw std::invalid_argument("PNG chunk exceeds input bounds");
        if (lodepng_chunk_check_crc(chunk)) throw std::invalid_argument("PNG chunk CRC mismatch");
        if (offset == 8) {
            if (!lodepng_chunk_type_equals(chunk, "IHDR") || length != 13)
                throw std::invalid_argument("PNG requires a single leading IHDR");
        } else if (lodepng_chunk_type_equals(chunk, "IHDR")) {
            throw std::invalid_argument("duplicate PNG IHDR");
        }
        if (lodepng_chunk_type_equals(chunk, "IDAT")) image_data = true;
        if (lodepng_chunk_type_equals(chunk, "tEXt")) {
            if (++comments > limits.comments) throw std::length_error("PNG comment count limit exceeded");
            if (length > limits.text_bytes - text_bytes) throw std::length_error("PNG total text byte limit exceeded");
            text_bytes += length;
            const auto* text = chunk + 8;
            const auto* separator = static_cast<const unsigned char*>(std::memchr(text, 0, length));
            if (!separator) throw std::invalid_argument("PNG text requires a keyword separator");
            const auto key_size = static_cast<std::size_t>(separator - text);
            if (!key_size || key_size > 79) throw std::invalid_argument("PNG text keyword must contain 1..79 bytes");
            if (length - key_size - 1 > limits.value_bytes) throw std::length_error("PNG text value byte limit exceeded");
            checked(lodepng_inspect_chunk(&state.value, offset, input, bytes.size()));
            if (!state.value.info_png.text_num) throw std::runtime_error("PNG text inspection returned no entry");
            const auto index = state.value.info_png.text_num - 1;
            // Both observed native strings and this library terminate at the first NUL.
            result[state.value.info_png.text_keys[index]] = state.value.info_png.text_strings[index];
        }
        if (lodepng_chunk_type_equals(chunk, "IEND")) {
            if (length || !image_data || offset + 12 != bytes.size())
                throw std::invalid_argument("PNG requires IDAT and a final empty IEND");
            return result;
        }
        const auto* next = lodepng_chunk_next_const(chunk, input + bytes.size());
        if (next <= chunk || next != chunk + length + 12) throw std::invalid_argument("invalid PNG chunk advance");
        offset = static_cast<std::size_t>(next - input);
    }
    throw std::invalid_argument("PNG is missing final IEND");
}
}
