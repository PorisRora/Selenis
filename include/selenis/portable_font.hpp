// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "font_state.hpp"
#include "freetype_font.hpp"
#include <map>
#include <string>
#include <vector>

namespace selenis {
struct PortableFontStacks { FontStack active, page_start; };
struct PortableFontState {
    FontStyle defaults;
    std::map<std::string, PortableFontStacks, std::less<>> messages;
    static constexpr std::uint32_t current_version = 2;
    std::uint32_t version = current_version;
};
struct PortableFontFace {
    std::uint32_t id = 0;
    std::string source;
    std::uint64_t encoded_bytes = 0;
    std::string encoded_sha1;
};
struct PortableFontArchive {
    static constexpr std::uint32_t current_version = 2;
    std::uint32_t version = current_version;
    std::string backend_identity; // Includes rasterizer profile and FT version.
    std::uint32_t face_index = 0;
    std::vector<PortableFontFace> faces;
};
struct PortableFontSelection {
    std::string requested_face, active_face;
    unsigned requested_size = 0;
    std::uint32_t active_font = 0; // Archive-local; zero is the cold null face.
    bool resource_missing = false;
    unsigned requested_flags = 0, active_size = 0, active_flags = 0;
};
// Pure validation and logical byte charges; no resource or rasterizer work.
std::size_t portable_font_state_bytes(const PortableFontState& state);
std::size_t portable_font_archive_bytes(const PortableFontArchive& archive);
void validate_portable_font_style(const FontStyle& style, std::uint32_t version = 1);
void validate_portable_font_selection(const PortableFontSelection& selection,
                                      const PortableFontArchive& archive);
} // namespace selenis
