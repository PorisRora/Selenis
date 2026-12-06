// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <string_view>

namespace selenis {
// Fixed Rev3294 GeneralEase selector values, also used by the text wire.
enum class GeneralEase : std::uint32_t {
    none, easein_quad, easeout_quad, easeinout_quad,
    easein_cubic, easeout_cubic, easeinout_cubic,
    easein_quart, easeout_quart, easeinout_quart,
    easein_quint, easeout_quint, easeinout_quint,
    easein_expo, easeout_expo, easeinout_expo,
    easein_circ, easeout_circ, easeinout_circ,
    easein_sine, easeout_sine, easeinout_sine,
    easein_back, easeout_back, easeinout_back,
    easein_elastic, easeout_elastic, easeinout_elastic,
    easein_bounce, easeout_bounce, easeinout_bounce, native_default
};
GeneralEase parse_general_ease(std::string_view token) noexcept;
double evaluate_general_ease(GeneralEase ease, double elapsed, double from, double change, double duration);
} // namespace selenis
