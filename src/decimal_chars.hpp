// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <charconv>
#include <type_traits>

#ifdef __ANDROID__
#include <fast_float/fast_float.h>
#endif

namespace selenis {

template<class Float>
std::from_chars_result parse_decimal_chars(const char* begin, const char* end, Float& value) {
#ifdef __ANDROID__
    if constexpr (std::is_floating_point_v<Float>) {
        const auto parsed = fast_float::from_chars(begin, end, value);
        return {parsed.ptr, parsed.ec};
    } else {
        return std::from_chars(begin, end, value);
    }
#else
    return std::from_chars(begin, end, value);
#endif
}

} // namespace selenis
