// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/packs.hpp"

namespace selenis::detail {
struct PackHeader {
    PackFormat format;
    std::size_t index_bytes;
};
struct PackRecord {
    std::uint64_t offset, amount;
};
struct PackIndex {
    std::map<std::string, PackRecord> files;
    std::array<unsigned char, 20> mask{};
    std::uint64_t byte_count = 0;
};
PackHeader decode_pack_header(std::string_view header, std::uint64_t archive_bytes,
                              std::size_t max_index_bytes);
std::string utf8_pack_key(std::string_view path);
PackIndex decode_pack_index(PackFormat format, std::string_view index,
                            std::uint64_t archive_bytes, std::size_t max_files,
                            std::uint64_t max_member_bytes, std::uint64_t max_total_bytes,
                            bool utf8_names = false);
}
