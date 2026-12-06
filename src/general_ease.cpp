// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/general_ease.hpp"
#include "fused_binary64.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>

namespace selenis {
GeneralEase parse_general_ease(std::string_view token) noexcept {
    constexpr std::array<std::string_view, 31> names{{
        "none", "easein_quad", "easeout_quad", "easeinout_quad",
        "easein_cubic", "easeout_cubic", "easeinout_cubic", "easein_quart", "easeout_quart", "easeinout_quart",
        "easein_quint", "easeout_quint", "easeinout_quint", "easein_expo", "easeout_expo", "easeinout_expo",
        "easein_circ", "easeout_circ", "easeinout_circ", "easein_sine", "easeout_sine", "easeinout_sine",
        "easein_back", "easeout_back", "easeinout_back", "easein_elastic", "easeout_elastic", "easeinout_elastic",
        "easein_bounce", "easeout_bounce", "easeinout_bounce"
    }};
    const auto found = std::find(names.begin(), names.end(), token);
    return found == names.end() ? GeneralEase::native_default : GeneralEase(found - names.begin());
}
namespace {
using detail::fused_binary64_nearest;
// Independent compatibility evaluator of the pinned default-coefficient
// contract. It returns double; the actual property receiver stores float once.
double bounce_shape(double x) {
    if (x < double(0.3636363744735718f)) return x * (7.5625 * x);
    double offset;
    if (x < double(0.7272727489471436f)) { x += double(-0.5454545617103577f); offset = .75; }
    else if (x < double(0.9090909361839294f)) { x += double(-0.8181818127632141f); offset = .9375; }
    else { x += double(-0.9545454382896423f); offset = .984375; }
    return fused_binary64_nearest(7.5625 * x, x, offset);
}
double bounce_in_value(double t, double change, double duration) {
    return change - fused_binary64_nearest(change, bounce_shape((duration - t) / duration), 0.0);
}
} // namespace

double evaluate_general_ease(GeneralEase ease, double t, double from, double change, double duration) {
    if (!std::isfinite(t) || !std::isfinite(from) || !std::isfinite(change)
        || duration <= 0 || t < 0 || t > duration || std::uint32_t(ease) > 31)
        throw std::invalid_argument("GeneralEase requires finite positive-duration ordinary inputs");
    if (ease == GeneralEase::none || ease == GeneralEase::native_default)
        return fused_binary64_nearest(change / duration, t, from);
    const auto x = t / duration;
    const auto twice = t / (duration * .5);
    switch (ease) {
    case GeneralEase::easein_quad: return fused_binary64_nearest(change * x, x, from);
    case GeneralEase::easeout_quad: return fused_binary64_nearest(-change * x, x - 2, from);
    case GeneralEase::easeinout_quad: return twice < 1 ? fused_binary64_nearest(change * .5 * twice, twice, from)
        : fused_binary64_nearest(-change * .5, fused_binary64_nearest(twice - 1, twice - 3, -1.0), from);
    case GeneralEase::easein_cubic: return fused_binary64_nearest(x * (change * x), x, from);
    case GeneralEase::easeout_cubic: { const auto q = x - 1; return fused_binary64_nearest(change, fused_binary64_nearest(q * q, q, 1.0), from); }
    case GeneralEase::easeinout_cubic: { const auto q = twice - 2;
        return twice < 1 ? fused_binary64_nearest(twice * (change * .5 * twice), twice, from)
            : fused_binary64_nearest(change * .5, fused_binary64_nearest(q * q, q, 2.0), from); }
    case GeneralEase::easein_quart: { auto c = change * x; c = x * c; c = x * c; return fused_binary64_nearest(c, x, from); }
    case GeneralEase::easeout_quart: { const auto q = x - 1;
        return fused_binary64_nearest(-change, fused_binary64_nearest((q * q) * q, q, -1.0), from); }
    case GeneralEase::easeinout_quart: {
        if (twice < 1) { auto c = change * .5 * twice; c = twice * c; c = twice * c; return fused_binary64_nearest(c, twice, from); }
        const auto q = twice - 2; return fused_binary64_nearest(-change * .5, fused_binary64_nearest((q * q) * q, q, -2.0), from); }
    case GeneralEase::easein_quint: { auto c = change * x; c = x * c; c = x * c; c = x * c; return fused_binary64_nearest(c, x, from); }
    case GeneralEase::easeout_quint: { const auto q = x - 1; auto c = q * q; c = q * c; c = q * c;
        return fused_binary64_nearest(change, fused_binary64_nearest(c, q, 1.0), from); }
    case GeneralEase::easeinout_quint: {
        if (twice < 1) { auto c = change * .5 * twice; c = twice * c; c = twice * c; c = twice * c; return fused_binary64_nearest(c, twice, from); }
        const auto q = twice - 2; auto c = q * q; c = q * c; c = q * c;
        return fused_binary64_nearest(change * .5, fused_binary64_nearest(c, q, 2.0), from); }
    case GeneralEase::easein_expo: return t == 0 ? from : fused_binary64_nearest(change, std::exp2((x - 1) * 10), from);
    case GeneralEase::easeout_expo: return t == duration ? from + change
        : fused_binary64_nearest(change, 1 - std::exp2((t * -10) / duration), from);
    case GeneralEase::easeinout_expo: { if (t == 0) return from; if (t == duration) return from + change;
        const auto q = twice - 1; return fused_binary64_nearest(change * .5, q < 0 ? std::exp2(q * 10) : 2 - std::exp2(q * -10), from); }
    case GeneralEase::easein_circ: return fused_binary64_nearest(-change, std::sqrt(fused_binary64_nearest(-x, x, 1.0)) - 1, from);
    case GeneralEase::easeout_circ: return fused_binary64_nearest(change, std::sqrt(fused_binary64_nearest(1 - x, x - 1, 1.0)), from);
    case GeneralEase::easeinout_circ: return twice < 1
        ? fused_binary64_nearest(change * -.5, std::sqrt(fused_binary64_nearest(-twice, twice, 1.0)) - 1, from)
        : fused_binary64_nearest(change * .5, std::sqrt(fused_binary64_nearest(2 - twice, twice - 2, 1.0)) + 1, from);
    case GeneralEase::easein_sine: return from + fused_binary64_nearest(-change, std::cos(x * double(1.5707963705062866f)), change);
    case GeneralEase::easeout_sine: return fused_binary64_nearest(change, std::sin(x * double(1.5707963705062866f)), from);
    case GeneralEase::easeinout_sine: return fused_binary64_nearest(change * -.5,
        std::cos((t * double(3.1415927410125732f)) / duration) - 1, from);
    case GeneralEase::easein_back: { const auto s = double(1.7015800476074219f);
        return fused_binary64_nearest(x * (change * x), fused_binary64_nearest(s + 1, x, -s), from); }
    case GeneralEase::easeout_back: { const auto s = double(1.7015800476074219f), q = x - 1;
        return fused_binary64_nearest(change, fused_binary64_nearest(q * q, fused_binary64_nearest(s + 1, q, s), 1.0), from); }
    case GeneralEase::easeinout_back: { const auto s = double(1.7015800476074219f) * double(1.524999976158142f);
        const auto q = twice < 1 ? twice : twice - 2, c = fused_binary64_nearest(s + 1, q, twice < 1 ? -s : s);
        return fused_binary64_nearest(change * .5, twice < 1 ? (q * q) * c : fused_binary64_nearest(q * q, c, 2.0), from); }
    case GeneralEase::easein_elastic:
    case GeneralEase::easeout_elastic:
    case GeneralEase::easeinout_elastic: {
        if (t == 0) return from; if (t == duration) return from + change;
        const auto period = duration * double(ease == GeneralEase::easeinout_elastic ? .45000001788139343f : .30000001192092896f);
        const auto quarter = period * .25, circle = double(6.2831854820251465f);
        if (ease == GeneralEase::easeout_elastic) {
            const auto wave = std::sin((fused_binary64_nearest(x, duration, -quarter) * circle) / period);
            return from + fused_binary64_nearest(std::exp2(x * -10) * change, wave, change);
        }
        const auto q = ease == GeneralEase::easeinout_elastic ? twice - 1 : x - 1;
        const auto wave = std::sin((fused_binary64_nearest(q, duration, -quarter)
            * (ease == GeneralEase::easein_elastic ? -circle : circle)) / period);
        if (ease == GeneralEase::easein_elastic) return fused_binary64_nearest(std::exp2(q * 10) * change, wave, from);
        return q < 0 ? fused_binary64_nearest((std::exp2(q * 10) * change) * wave, -.5, from)
            : from + fused_binary64_nearest((std::exp2(q * -10) * change) * wave, .5, change);
    }
    case GeneralEase::easein_bounce: return from + bounce_in_value(t, change, duration);
    case GeneralEase::easeout_bounce: return fused_binary64_nearest(change, bounce_shape(x), from);
    case GeneralEase::easeinout_bounce: {
        if (t < duration * .5) return fused_binary64_nearest(bounce_in_value(t + t, change, duration), .5, from);
        const auto shape = bounce_shape(fused_binary64_nearest(t, 2.0, -duration) / duration);
        return from + fused_binary64_nearest(fused_binary64_nearest(change, shape, 0.0), .5, change * .5);
    }
    default: throw std::invalid_argument("unsupported GeneralEase token");
    }
}
} // namespace selenis
