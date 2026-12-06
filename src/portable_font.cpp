// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/portable_font.hpp"
#include <cmath>
#include <stdexcept>

namespace selenis {
namespace {
void text(std::string_view value, std::size_t limit) {
    if (value.size() > limit || value.find('\0') != value.npos)
        throw std::invalid_argument("portable font string exceeds its name/face contract");
}
void signed_bound(int value, int bound) {
    if (value < -bound || value > bound) throw std::invalid_argument("portable font property exceeds its bound");
}
void optional_signed(const std::optional<int>& value, int bound, bool positive = false) {
    if (!value) return;
    signed_bound(*value, bound);
    if (positive && *value <= 0) throw std::invalid_argument("portable font extent must be positive");
}
std::size_t style_bytes(const FontStyle& value, std::uint32_t version) {
    validate_portable_font_style(value,version);
    return 128 + value.face.size() + value.ruby_face.size() + (value.layout.align ? value.layout.align->size() : 0)
        + (version >= 2 ? 17 : 0);
}
void charge(std::size_t& total, std::size_t bytes, std::size_t maximum) {
    if (bytes > maximum - total) throw std::length_error("portable font aggregate budget exceeded");
    total += bytes;
}
}
void validate_font_style(const FontStyle& s) {
    text(s.face, FontState::maximum_face_bytes); text(s.ruby_face, FontState::maximum_face_bytes);
    if (!s.size || s.size > 512 || s.shadow > 64 || s.outline > 64
        || s.ruby_shadow > 64 || s.ruby_outline > 64 || s.flags > 3 || s.overflow > 1)
        throw std::invalid_argument("portable font has an unsupported property");
    if (!std::isfinite(s.alpha) || s.alpha < 0 || s.alpha > 1 || !std::isfinite(s.rotate)
        || std::abs(s.rotate) > 1000000 || !std::isfinite(s.xscale) || std::abs(s.xscale) > 10000
        || !std::isfinite(s.yscale) || std::abs(s.yscale) > 10000)
        throw std::invalid_argument("font birth properties exceed finite ordinary bounds");
    optional_signed(s.layout.left, 1000000); optional_signed(s.layout.top, 1000000);
    optional_signed(s.layout.width, 1000000, true); optional_signed(s.layout.height, 1000000, true);
    optional_signed(s.layout.space_top, 100000); optional_signed(s.layout.space_middle, 100000);
    optional_signed(s.layout.space_bottom, 100000);
    signed_bound(s.layout.kerning, 512); signed_bound(s.layout.ruby_kerning, 512);
    if (s.layout.ruby_size && *s.layout.ruby_size > 512)
        throw std::invalid_argument("portable font ruby size exceeds its bound");
    if (s.layout.align && *s.layout.align != "left" && *s.layout.align != "center"
        && *s.layout.align != "right" && *s.layout.align != "equalize")
        throw std::invalid_argument("portable font alignment is unsupported");
}
void validate_portable_font_style(const FontStyle& s, std::uint32_t version) {
    if (!version || version > PortableFontState::current_version)
        throw std::invalid_argument("unsupported portable font style version");
    validate_font_style(s);
    if (version == 1 && (s.alpha != 1 || s.rotate != 0 || s.xscale != 1 || s.yscale != 1 || s.vertical))
        throw std::invalid_argument("portable font wire has no birth-affine or vertical fields");
}
std::size_t portable_font_state_bytes(const PortableFontState& state) {
    if (!state.version || state.version > PortableFontState::current_version)
        throw std::invalid_argument("unsupported portable font state version");
    if (state.messages.size() > FontState::maximum_messages)
        throw std::length_error("portable font message budget exceeded");
    std::size_t bytes = style_bytes(state.defaults,state.version);
    for (const auto& item : state.messages) {
        text(item.first, FontState::maximum_message_bytes);
        charge(bytes, 8 + item.first.size(), FontState::maximum_bytes);
        for (const auto* stack : {&item.second.active, &item.second.page_start}) {
            if (stack->empty() || stack->size() > FontState::maximum_stack)
                throw std::invalid_argument("portable font stack lacks its floor or exceeds its bound");
            for (const auto& style : *stack) charge(bytes, style_bytes(style,state.version), FontState::maximum_bytes);
        }
    }
    return bytes;
}
std::size_t portable_font_archive_bytes(const PortableFontArchive& archive) {
    if (archive.version != PortableFontArchive::current_version || archive.face_index > 65535
        || archive.faces.size() > 64)
        throw std::invalid_argument("unsupported portable font archive version/count/index");
    text(archive.backend_identity, 1024);
    if (archive.backend_identity.empty() && !archive.faces.empty())
        throw std::invalid_argument("portable font archive requires its backend identity");
    std::size_t payload = 16 + archive.backend_identity.size(), encoded = 0;
    for (std::size_t i = 0; i < archive.faces.size(); ++i) {
        const auto& face = archive.faces[i];
        text(face.source, 1024);
        if (face.id != i + 1 || face.source.empty() || !face.encoded_bytes
            || face.encoded_bytes > 32 * 1024 * 1024 || face.encoded_sha1.size() != 40
            || face.encoded_sha1.find_first_not_of("0123456789abcdef") != std::string::npos)
            throw std::invalid_argument("portable font face ID/encoded bytes are invalid");
        charge(encoded, static_cast<std::size_t>(face.encoded_bytes), 128 * 1024 * 1024);
        payload += 56 + face.source.size();
    }
    return payload;
}
void validate_portable_font_selection(const PortableFontSelection& s, const PortableFontArchive& archive) {
    text(s.requested_face, 1024); text(s.active_face, 1024);
    if (!s.requested_size || s.requested_size > 512 || s.active_font > archive.faces.size()
        || archive.backend_identity.empty() || (!s.active_font && (!s.resource_missing || !s.active_face.empty()))
        || (!s.resource_missing && s.active_face != s.requested_face) || s.requested_flags > 3
        || (s.active_font && (!s.active_size || s.active_size > 512 || s.active_flags > 3))
        || (!s.active_font && (s.active_size || s.active_flags)))
        throw std::invalid_argument("portable font requested/active/missing state is inconsistent");
}
} // namespace selenis
