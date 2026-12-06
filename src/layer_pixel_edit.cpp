// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/layer_pixel_edit.hpp"
#include <algorithm>
#include <limits>
#include <stdexcept>

namespace selenis {
namespace {
bool ascii_space(unsigned char value) noexcept {
    return value == ' ' || (value >= '\t' && value <= '\r');
}
std::string_view c_prefix(std::string_view value) noexcept {
    return value.substr(0, value.find('\0'));
}
int hex_digit(unsigned char value) noexcept {
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}
std::string_view field(const ScriptTag& tag, const char* key) {
    const auto found = tag.parameters.find(key);
    return found == tag.parameters.end() ? std::string_view{} : found->second;
}

// Android's unsigned long is 64 bits; Windows unsigned long is 32. Keep
// strtoul's sign and overflow behavior independent of the compiling host.
std::uint64_t hex_unsigned_long(std::string_view value) noexcept {
    value = c_prefix(value);
    std::size_t cursor = 0;
    while (cursor < value.size() && ascii_space(static_cast<unsigned char>(value[cursor]))) ++cursor;
    bool negative = false;
    if (cursor < value.size() && (value[cursor] == '+' || value[cursor] == '-')) {
        negative = value[cursor] == '-'; ++cursor;
    }
    if (value.size() - cursor >= 3 && value[cursor] == '0'
        && (value[cursor + 1] == 'x' || value[cursor + 1] == 'X')
        && hex_digit(static_cast<unsigned char>(value[cursor + 2])) >= 0) cursor += 2;
    std::uint64_t result = 0;
    bool overflow = false;
    constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
    for (; cursor < value.size(); ++cursor) {
        const int digit = hex_digit(static_cast<unsigned char>(value[cursor]));
        if (digit < 0) break;
        if (result > (maximum - static_cast<unsigned>(digit)) / 16) overflow = true;
        else if (!overflow) result = result * 16 + static_cast<unsigned>(digit);
    }
    if (overflow) return maximum;
    return negative ? std::uint64_t(0) - result : result;
}

std::int32_t position(std::string_view value) {
    value = c_prefix(value);
    std::size_t cursor = 0;
    while (cursor < value.size() && ascii_space(static_cast<unsigned char>(value[cursor]))) ++cursor;
    bool negative = false;
    if (cursor < value.size() && (value[cursor] == '+' || value[cursor] == '-')) {
        negative = value[cursor] == '-'; ++cursor;
    }
    const auto maximum = std::uint64_t(INT32_MAX) + unsigned(negative);
    std::uint64_t result = 0;
    for (; cursor < value.size() && value[cursor] >= '0' && value[cursor] <= '9'; ++cursor) {
        const auto digit = unsigned(value[cursor] - '0');
        if (result > (maximum - digit) / 10)
            throw std::out_of_range("lyedit position exceeds the supported native int32 input domain");
        result = result * 10 + digit;
    }
    if (negative && result == std::uint64_t(INT32_MAX) + 1) return INT32_MIN;
    const auto signed_result = static_cast<std::int32_t>(result);
    return negative ? -signed_result : signed_result;
}
CpuSurfaceFormat format(unsigned raw) {
    if (raw == 1) return CpuSurfaceFormat::rgbx;
    if (raw == 2) return CpuSurfaceFormat::rgba;
    throw std::invalid_argument("lyedit requires an evidenced raw1 or raw2 source format");
}
}

std::array<unsigned char, 4> parse_layer_pixel_edit_color(std::string_view text) {
    auto color = static_cast<std::uint32_t>(hex_unsigned_long(text));
    // Native strtoul sees the C prefix, but its separate alpha rule reads the
    // complete owned String length, including bytes following an embedded NUL.
    if (text.size() == 6 || (text.size() == 8 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')))
        color |= 0xff000000U;
    return {static_cast<unsigned char>(color >> 16), static_cast<unsigned char>(color >> 8),
            static_cast<unsigned char>(color), static_cast<unsigned char>(color >> 24)};
}

LayerPixelEditRequest parse_layer_pixel_edit(const ScriptTag& tag) {
    (void)validate_tag(tag); // Bounded project ingress; parameter values may contain NUL.
    if (tag.name != "lyedit") throw std::invalid_argument("pixel edit parser requires lyedit");
    LayerPixelEditRequest result;
    result.id = field(tag, "id"); result.string_charset = tag.string_charset;
    const auto mode = field(tag, "mode");
    if (mode == "negative") result.mode = LayerPixelEditMode::negative;
    else if (mode == "gray") result.mode = LayerPixelEditMode::gray;
    else if (mode == "sepia") result.mode = LayerPixelEditMode::sepia;
    else if (mode == "add") result.mode = LayerPixelEditMode::add;
    else if (mode == "multiply") result.mode = LayerPixelEditMode::multiply;
    else if (mode == "blend") result.mode = LayerPixelEditMode::blend;
    if (result.mode == LayerPixelEditMode::add || result.mode == LayerPixelEditMode::multiply)
        result.color = parse_layer_pixel_edit_color(field(tag, "color"));
    else if (result.mode == LayerPixelEditMode::blend) {
        result.file = field(tag, "file");
        result.left = position(field(tag, "left")); result.top = position(field(tag, "top"));
    }
    return result;
}

RenderLimits layer_pixel_edit_render_limits(ImageLimits limits) {
    if (!limits.max_dimension || !limits.max_rgba_bytes)
        throw std::invalid_argument("lyedit source image bounds must be positive");
    if (limits.max_rgba_bytes > std::numeric_limits<std::size_t>::max() / 2)
        throw std::length_error("lyedit pair storage budget exceeds the representable byte domain");
    RenderLimits result;
    result.max_dimension = limits.max_dimension;
    result.max_frame_bytes = limits.max_rgba_bytes;
    result.max_texture_bytes = limits.max_rgba_bytes * 2;
    return result;
}

LayerPixelEditResult layer_pixel_edit_native_failure(LayerPixelEditKnownFailure failure) {
    // Exact NUL-excluded bytes, pinned through ELF-VA reads. Do not substitute
    // wording, decode using tag.string_charset, or merge distinct predicates.
    switch (failure) {
    case LayerPixelEditKnownFailure::ordinary_surface_absent: // 0x3a1ade, 42 B
        return {"\x82\xb1\x82\xcc\x83\x8c\x83\x43\x83\x84\x81\x5b\x82\xc9\x82\xcd\x83\x54\x81\x5b\x83\x74\x83\x46\x83\x43\x83\x58\x82\xaa\x82\xa0\x82\xe8\x82\xdc\x82\xb9\x82\xf1\x81\x42"};
    case LayerPixelEditKnownFailure::ordinary_scanline0_unavailable: // 0x38d8d1, 38 B
        return {"\x82\xb1\x82\xcc\x83\x8c\x83\x43\x83\x84\x81\x5b\x82\xcd\x83\x73\x83\x4e\x83\x5a\x83\x8b\x91\x80\x8d\xec\x82\xc5\x82\xab\x82\xdc\x82\xb9\x82\xf1\x81\x42"};
    case LayerPixelEditKnownFailure::animation_surface_absent: // 0x382828, 78 B
        return {"\x82\xb1\x82\xcc\x83\x41\x83\x6a\x83\x81\x81\x5b\x83\x56\x83\x87\x83\x93\x83\x8c\x83\x43\x83\x84\x81\x5b\x82\xc9\x82\xcd\x83\x54\x81\x5b\x83\x74\x83\x46\x83\x43\x83\x58\x82\xaa\x8a\xdc\x82\xdc\x82\xea\x82\xc4\x82\xa2\x82\xc8\x82\xa2\x83\x74\x83\x8c\x81\x5b\x83\x80\x82\xaa\x82\xa0\x82\xe8\x82\xdc\x82\xb7\x81\x42"};
    case LayerPixelEditKnownFailure::animation_scanline0_unavailable: // 0x39fed8, 70 B
        return {"\x82\xb1\x82\xcc\x83\x41\x83\x6a\x83\x81\x81\x5b\x83\x56\x83\x87\x83\x93\x83\x8c\x83\x43\x83\x84\x81\x5b\x82\xc9\x82\xcd\x83\x73\x83\x4e\x83\x5a\x83\x8b\x91\x80\x8d\xec\x82\xc5\x82\xab\x82\xc8\x82\xa2\x83\x74\x83\x8c\x81\x5b\x83\x80\x82\xaa\x82\xa0\x82\xe8\x82\xdc\x82\xb7\x81\x42"};
    case LayerPixelEditKnownFailure::blend_load_absent: // 0x373ba7, 52 B
        return {"\x8e\x77\x92\xe8\x82\xb3\x82\xea\x82\xbd\x83\x74\x83\x40\x83\x43\x83\x8b\x82\xcd\x8c\xa9\x82\xc2\x82\xa9\x82\xe7\x82\xc8\x82\xa2\x82\xa9\x81\x41\x94\xf1\x91\xce\x89\x9e\x8c\x60\x8e\xae\x82\xc5\x82\xb7\x81\x42"};
    case LayerPixelEditKnownFailure::blend_scanline0_unavailable: // 0x380189, 79 B
        return {"\x82\xb1\x82\xcc\x89\xe6\x91\x9c\x82\xcd\x95\xca\x82\xcc\x83\x8c\x83\x43\x83\x84\x81\x5b\x82\xc9 economize=\"1\" \x82\xc5\x93\xc7\x82\xdd\x8d\x9e\x82\xdc\x82\xea\x82\xc4\x82\xa2\x82\xe9\x82\xbd\x82\xdf\x81\x41\x8e\x67\x97\x70\x82\xc5\x82\xab\x82\xdc\x82\xb9\x82\xf1\x81\x42"};
    }
    throw std::invalid_argument("unknown native pixel edit failure predicate");
}

LayerPixelEditResult consume_layer_pixel_edit_source(SurfaceCache& cache,
    const SurfaceSource& source, LayerPixelEditReceiverKind receiver,
    const ScriptTag& tag, const LayerPixelEditConsumer& consumer,
    ImageLimits image_limits, RenderLimits render_limits) {
    if (receiver != LayerPixelEditReceiverKind::ordinary && receiver != LayerPixelEditReceiverKind::animation_frame)
        throw std::invalid_argument("unknown pixel edit receiver kind");
    if (!source)
        return layer_pixel_edit_native_failure(receiver == LayerPixelEditReceiverKind::ordinary
            ? LayerPixelEditKnownFailure::ordinary_surface_absent : LayerPixelEditKnownFailure::animation_surface_absent);
    if (!consumer.publish_source)
        throw std::invalid_argument("pixel edit needs its actual SetSurface receiver");
    // A gray/GPU-only producer is an explicit unsupported scope, not an
    // invented native null-row failure from a Lock return or format number.
    if (!source->rgba_image())
        throw std::invalid_argument("pixel edit source has no supported CPU RGBA storage");
    auto edit = cache.prepare_source_edit(source);
    consumer.publish_source(edit.source());
    const auto request = parse_layer_pixel_edit(tag);
    if (!request.has_kernel()) { edit.finish(); return {}; }
    SurfaceSource blend;
    std::shared_ptr<const RgbaImage> sample;
    if (request.mode == LayerPixelEditMode::blend) {
        if (!consumer.load_blend)
            throw std::invalid_argument("pixel edit Blend needs its actual resource consumer");
        blend = consumer.load_blend(request);
        if (!blend) { edit.finish(); return layer_pixel_edit_native_failure(LayerPixelEditKnownFailure::blend_load_absent); }
        sample = blend->rgba_image();
        if (!sample) throw std::invalid_argument("pixel edit Blend source has no supported CPU RGBA storage");
    }
    apply_layer_pixel_edit_rows(edit.pixels(),unsigned(edit.source()->format()),request,
        sample.get(),blend ? unsigned(blend->format()) : 2,image_limits,render_limits);
    edit.finish();
    return {};
}

void apply_layer_pixel_edit_rows(MutableRgbaPixels destination, unsigned destination_format,
    const LayerPixelEditRequest& request, const RgbaImage* blend_source,
    unsigned blend_source_format, ImageLimits image_limits, RenderLimits render_limits) {
    if (!request.has_kernel()) return; // The caller already performed wrapper side effects.
    const auto destination_type = format(destination_format);
    switch (request.mode) {
    case LayerPixelEditMode::negative: edit_rgba_rows(destination, ImagePixelOperation::negative, {}, image_limits); return;
    case LayerPixelEditMode::gray: edit_rgba_rows(destination, ImagePixelOperation::gray, {}, image_limits); return;
    case LayerPixelEditMode::sepia: edit_rgba_rows(destination, ImagePixelOperation::sepia, {}, image_limits); return;
    case LayerPixelEditMode::add: edit_rgba_rows(destination, ImagePixelOperation::add, request.color, image_limits); return;
    case LayerPixelEditMode::multiply: edit_rgba_rows(destination, ImagePixelOperation::multiply, request.color, image_limits); return;
    case LayerPixelEditMode::blend: break;
    default: throw std::invalid_argument("unknown typed source pixel operation");
    }
    if (!blend_source) throw std::invalid_argument("lyedit Blend requires its actual decoded source image");
    const auto source_type = format(blend_source_format);
    if (blend_source->width > unsigned(INT32_MAX) || blend_source->height > unsigned(INT32_MAX))
        throw std::length_error("lyedit Blend rectangle exceeds its supported int32 dimensions");
    const auto admitted = layer_pixel_edit_render_limits(image_limits);
    if (blend_source->pixels.capacity() > image_limits.max_rgba_bytes)
        throw std::length_error("lyedit Blend source exceeds its individual image byte budget");
    render_limits.max_dimension = std::min(render_limits.max_dimension, admitted.max_dimension);
    render_limits.max_frame_bytes = std::min(render_limits.max_frame_bytes, admitted.max_frame_bytes);
    render_limits.max_texture_bytes = std::min(render_limits.max_texture_bytes, admitted.max_texture_bytes);
    const CpuSurfaceCopyRegion region{request.left, request.top, 0, 0,
        static_cast<int>(blend_source->width), static_cast<int>(blend_source->height)};
    if (destination_type == CpuSurfaceFormat::rgbx && source_type == CpuSurfaceFormat::rgbx)
        copy_cpu_surface_rows(destination, *blend_source, region, render_limits);
    else blend_cpu_surface_rows(destination, destination_type, *blend_source, source_type,
        region, {}, render_limits);
}

} // namespace selenis
