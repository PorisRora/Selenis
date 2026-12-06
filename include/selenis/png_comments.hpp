// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <map>
#include <string>
#include <string_view>

namespace selenis {
using PngComments = std::map<std::string, std::string>;
struct PngCommentLimits {
    std::size_t file_bytes = 8 * 1024 * 1024;
    std::size_t comments = 128;
    std::size_t text_bytes = 64 * 1024;
    std::size_t value_bytes = 16 * 1024;
    std::size_t chunks = 4096;
};
PngComments read_png_comments(std::string_view bytes, PngCommentLimits limits = {});
const char* png_comment_backend_version() noexcept;
}
