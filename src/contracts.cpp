// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/contracts.hpp"
#include <charconv>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace selenis {
namespace {
constexpr MethodRecord registry[] = {
#include "selenis/generated/api_registry.inc"
};
}
void validate_input(const InputSnapshot& input) {
    const auto finite = [](const Point& p) { return std::isfinite(p.x) && std::isfinite(p.y); };
    if (!finite(input.mouse) || input.touch_count < 0)
        throw std::invalid_argument("invalid host input snapshot");
    for (const auto& entry : input.touches)
        if (!finite(entry.second)) throw std::invalid_argument("non-finite host touch point");
}
std::uint32_t mask_milliseconds(std::uint64_t milliseconds) noexcept {
    return static_cast<std::uint32_t>(milliseconds & 0x7fffffffull);
}
std::uint32_t mask_frame_number(std::uint32_t number) noexcept {
    return number & 0x7fffffffu;
}
std::int32_t normalize_key_number(double value) {
    if (!std::isfinite(value))
        throw std::out_of_range("key number outside the verified finite int32 subset");
    const double truncated = std::trunc(value);
    if (truncated < std::numeric_limits<std::int32_t>::min()
        || truncated > std::numeric_limits<std::int32_t>::max())
        throw std::out_of_range("key number outside the verified finite int32 subset");
    return static_cast<std::int32_t>(truncated);
}
bool query_key(const InputSnapshot& input, std::int32_t key, KeyQuery query) noexcept {
    const auto found = input.keys.find(key);
    if (found == input.keys.end()) return false;
    switch (query) {
    case KeyQuery::push: return found->second.push;
    case KeyQuery::down: return found->second.down;
    case KeyQuery::down_edge: return found->second.down_edge;
    case KeyQuery::up_edge: return found->second.up_edge;
    case KeyQuery::decide: return found->second.decide;
    }
    return false;
}
std::string normalize_tag_number(double value) {
    static_assert(sizeof(float) == 4, "The inspected contract needs a 32-bit float");
    if (!std::isfinite(value) || std::abs(value) > std::numeric_limits<float>::max())
        throw std::out_of_range("tag number outside the verified finite float32 subset");
    const float narrowed = static_cast<float>(value);
    const double floored = std::floor(static_cast<double>(narrowed));
    if (!std::isfinite(floored) || floored < std::numeric_limits<std::int32_t>::min()
        || floored > std::numeric_limits<std::int32_t>::max())
        throw std::out_of_range("tag number outside the verified finite int32 subset");
    return std::to_string(static_cast<std::int32_t>(floored));
}
std::uint32_t parse_layer_color(std::string_view value) {
    if (value.size() >= 2 && value[0] == '0' && (value[1] == 'x' || value[1] == 'X'))
        value.remove_prefix(2);
    if (value.empty()) throw std::invalid_argument("empty layer color");
    std::uint32_t color = 0;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), color, 16);
    if (result.ec != std::errc{} || result.ptr != value.data() + value.size())
        throw std::invalid_argument("layer color outside the verified hexadecimal subset");
    return color;
}
const MethodRecord* find_reference(std::string_view name_space, std::string_view name) noexcept {
    for (const auto& row : registry)
        if (name_space == row.name_space && name == row.name) return &row;
    return nullptr;
}
bool implements_subset(std::string_view name_space, std::string_view name) noexcept {
    return name_space == "engine" && (name == "now" || name == "getMousePoint"
        || name == "getTouchPoint" || name == "getTouchCount" || name == "file"
        || name == "isFileExists" || name == "include" || name == "getFrameNumber"
        || name == "isPush" || name == "isDown" || name == "isDownEdge"
        || name == "isUpEdge" || name == "isDecide" || name == "convertEncoding" || name == "random"
        || name == "loadPngComments" || name == "setMagicPath"
        || name == "tag" || name == "enqueueTag" || name == "setTagFilter" || name == "debug" || name == "setLogFilter"
        || name == "var" || name == "setEventFilter" || name == "setEventHandler"
        || name == "getScriptStatus" || name == "getScriptWaitReason"
        || name == "getScriptBlock" || name == "getScriptSize"
        || name == "getScriptStack" || name == "setScriptStack" || name == "setScriptStatus"
        || name == "bindSurface" || name == "bindSurfaceAsync" || name == "unbindSurface"
        || name == "clearSurfaceLoadQueue" || name == "isLoadingSurface"
        || name == "overrideKey" || name == "setUseMultiTouch" || name == "setUseTouchHold"
        || name == "setFlickSensitivity" || name == "restoreFontCache" || name == "debugSkip" || name == "setHttpResponse");
}
std::size_t reference_count(std::string_view name_space) noexcept {
    std::size_t count = 0;
    for (const auto& row : registry) if (name_space == row.name_space) ++count;
    return count;
}
}
