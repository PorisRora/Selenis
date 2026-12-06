// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace selenis {
inline constexpr const char* version = "S-1";
inline constexpr std::int32_t reference_revision = 3294;
inline constexpr const char* reference_sha256 =
    "5d6c9d2c6ce0e6010f4e783a4dfe01961a8cf2643e0306b47492cfbbfc6f2d9d";
struct Point { double x = 0; double y = 0; };
struct RawLayerPoint { std::int32_t x = 0; std::int32_t y = 0; };
struct KeyState {
    bool push = false;
    bool down = false;
    bool down_edge = false;
    bool up_edge = false;
    bool decide = false;
};
enum class KeyQuery { push, down, down_edge, up_edge, decide };
struct InputSnapshot {
    Point mouse;
    // Independent integer pixel coordinates; zero is a project initial value.
    // Native layer hit uses centers of these pixels, drag uses mouse's float value.
    RawLayerPoint raw_mouse;
    std::map<std::int32_t, Point> touches;
    // Host count is not inferred from the coordinate map.
    std::int32_t touch_count = 0;
    // The host supplies independent states and frame identity; queries never consume them.
    std::map<std::int32_t, KeyState> keys;
    std::uint32_t frame_number = 0;
};
void validate_input(const InputSnapshot& input);
std::uint32_t mask_milliseconds(std::uint64_t milliseconds) noexcept;
std::uint32_t mask_frame_number(std::uint32_t number) noexcept;
std::int32_t normalize_key_number(double value);
bool query_key(const InputSnapshot& input, std::int32_t key, KeyQuery query) noexcept;
std::string normalize_tag_number(double value);
std::uint32_t parse_layer_color(std::string_view value);

struct MethodRecord {
    const char* name_space;
    const char* name;
    const char* cpp_signature;
    const char* address;
};
const MethodRecord* find_reference(std::string_view name_space, std::string_view name) noexcept;
bool implements_subset(std::string_view name_space, std::string_view name) noexcept;
std::size_t reference_count(std::string_view name_space) noexcept;
}
