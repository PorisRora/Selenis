// SPDX-License-Identifier: GPL-3.0-or-later
#include "decimal_chars.hpp"
#include "selenis/layer_transform.hpp"
#include "selenis/command_policy.hpp"
#include "selenis/layer_hit.hpp"
#include <charconv>
#include <cmath>
#include <stdexcept>

namespace selenis {
namespace {
constexpr double scalar_limit = 1e6;

bool digit(char value) noexcept { return value >= '0' && value <= '9'; }

double decimal(std::string_view text) {
    if (command_log_and_return) return command_atof(text);
    if (text.empty() || text.size() > 16 * 1024)
        throw std::invalid_argument("layer transform decimal exceeds text bounds");
    std::size_t at = 0;
    if (text[at] == '+' || text[at] == '-') ++at;
    bool digits = false;
    while (at < text.size() && digit(text[at])) { ++at; digits = true; }
    if (at < text.size() && text[at] == '.') {
        ++at;
        while (at < text.size() && digit(text[at])) { ++at; digits = true; }
    }
    if (!digits) throw std::invalid_argument("invalid layer transform decimal");
    if (at < text.size() && (text[at] == 'e' || text[at] == 'E')) {
        ++at;
        if (at < text.size() && (text[at] == '+' || text[at] == '-')) ++at;
        const auto start = at;
        while (at < text.size() && digit(text[at])) ++at;
        if (at == start) throw std::invalid_argument("invalid layer transform exponent");
    }
    if (at != text.size()) throw std::invalid_argument("trailing layer transform number bytes");
    if (text.front() == '+') text.remove_prefix(1);
    double result = 0;
    const auto parsed = parse_decimal_chars(text.data(), text.data() + text.size(), result);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()
        || !std::isfinite(result))
        throw std::invalid_argument("layer transform number outside finite representable range");
    return result;
}

void bounded(double value) {
    if (!std::isfinite(value) || std::abs(value) > scalar_limit)
        throw std::invalid_argument("layer transform scalar must be finite within one million");
}

float scalar(double value) {
    bounded(value);
    return static_cast<float>(value);
}

} // namespace

float normalize_layer_rotation(double value) {
    const float supplied = scalar(value);
    // The bounded domain keeps the native truncating int32 conversion defined.
    const auto turns = static_cast<int>(supplied) / 360;
    return supplied - static_cast<float>(turns * 360);
}

bool layer_transform_active(const LayerTransformState& state) noexcept {
    return state.scale.x > 0 && state.scale.y > 0;
}

bool layer_transform_field(std::string_view field) noexcept {
    return field == "left" || field == "top" || field == "anchorx" || field == "anchory"
        || field == "xscale" || field == "yscale" || field == "rotate"
        || field == "reversex" || field == "reversey";
}

bool layer_ignored_creation_field(std::string_view field) noexcept {
    return field == "file" || field == "width" || field == "height" || field == "color"
        || field == "mask" || field == "x" || field == "y" || field == "zoom";
}

LayerTransformState prepare_layer_transform(const ScriptTag& tag,
                                           const LayerTransformState& current) {
    auto next = current;
    for (const auto& field : tag.parameters) {
        if (!layer_transform_field(field.first)) continue;
        if (field.first == "reversex" || field.first == "reversey") {
            // Pinned SetProperty uses a complete string switch, not atoi:
            // only the exact one-byte zero disables this axis.
            if (field.first == "reversex") next.reverse_x = field.second != "0";
            else next.reverse_y = field.second != "0";
            continue;
        }
        const auto value = decimal(field.second);
        if (field.first == "left") next.position.x = scalar(value);
        else if (field.first == "top") next.position.y = scalar(value);
        else if (field.first == "anchorx") next.anchor.x = scalar(value);
        else if (field.first == "anchory") next.anchor.y = scalar(value);
        else if (field.first == "xscale") next.scale.x = scalar(value) / 100.f;
        else if (field.first == "yscale") next.scale.y = scalar(value) / 100.f;
        else if (field.first == "rotate") next.rotation_degrees = normalize_layer_rotation(value);
    }
    // Validate the final candidate, so a combined anchor/scale update is not
    // rejected because of a transient matrix from parameter iteration order.
    (void)compose_layer_transform(next);
    return next;
}

Affine2D compose_layer_transform(const LayerTransformState& state) {
    const double px = scalar(state.position.x), py = scalar(state.position.y);
    const double ax = scalar(state.anchor.x), ay = scalar(state.anchor.y);
    const double scale_x = scalar(state.scale.x), scale_y = scalar(state.scale.y);
    const double degrees = scalar(state.rotation_degrees);
    // Nonpositive scale is held/queryable but suppresses native Execute/Display.
    // A finite degenerate matrix also keeps standalone raster consumers inert.
    if (scale_x <= 0 || scale_y <= 0) return {0,0,0,0,px,py};
    const double sx = scale_x * (state.reverse_x ? -1 : 1);
    const double sy = scale_y * (state.reverse_y ? -1 : 1);
    // Standard mathematical composition is original project code. Degree units
    // are statically verified; native float rounding/epsilon rules are not copied.
    constexpr double pi = 3.14159265358979323846;
    const double radians = std::fmod(degrees, 360.0) / 180.0 * pi;
    const double cosine = std::cos(radians), sine = std::sin(radians);
    Affine2D result{cosine * sx, sine * sx, -sine * sy, cosine * sy, 0, 0};
    result.tx = px + ax - result.a * ax - result.c * ay;
    result.ty = py + ay - result.b * ax - result.d * ay;
    for (const auto value : {result.a, result.b, result.c, result.d, result.tx, result.ty})
        bounded(value);
    const float determinant = static_cast<float>(result.a) * static_cast<float>(result.d)
        - static_cast<float>(result.b) * static_cast<float>(result.c);
    if (!std::isfinite(determinant) || determinant == 0
        || !inverse_layer_hit_transform(result))
        throw std::invalid_argument("layer transform exceeds the invertible float hit geometry scope");
    return result;
}

} // namespace selenis
