// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__aarch64__)
#include <arm_neon.h>
#define SELENIS_PNG_HAS_PAETH_SIMD 1
#elif defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#define SELENIS_PNG_HAS_PAETH_SIMD 1
#endif

#ifdef SELENIS_PNG_HAS_PAETH_SIMD
namespace selenis::detail {

#if defined(__aarch64__)
using PaethPixel = uint8x8_t;
inline PaethPixel paeth_zero() { return vdup_n_u8(0); }
inline PaethPixel paeth_load(const unsigned char* bytes) {
    std::uint32_t word;
    std::memcpy(&word, bytes, sizeof(word));
    return vreinterpret_u8_u64(vcreate_u64(word));
}
inline std::uint32_t paeth_first_word(PaethPixel value) {
    return vget_lane_u32(vreinterpret_u32_u8(value), 0);
}
inline PaethPixel paeth_pixel(PaethPixel encoded, PaethPixel left, PaethPixel above, PaethPixel upper_left) {
    const auto a = vreinterpretq_s16_u16(vsubl_u8(above, upper_left));
    const auto b = vreinterpretq_s16_u16(vsubl_u8(left, upper_left));
    const auto pa = vabsq_s16(a);
    const auto pb = vabsq_s16(b);
    const auto pc = vabsq_s16(vaddq_s16(a, b));
    const auto nearest_ab = vbsl_u8(vmovn_u16(vcleq_s16(pa, pb)), left, above);
    const auto predictor = vbsl_u8(vmovn_u16(vcltq_s16(pc, vminq_s16(pa, pb))), upper_left, nearest_ab);
    return vadd_u8(encoded, predictor);
}
#else
using PaethPixel = __m128i;
inline PaethPixel paeth_zero() { return _mm_setzero_si128(); }
inline PaethPixel paeth_load(const unsigned char* bytes) {
    int word;
    static_assert(sizeof(word) == 4);
    std::memcpy(&word, bytes, sizeof(word));
    return _mm_unpacklo_epi8(_mm_cvtsi32_si128(word), paeth_zero());
}
inline std::uint32_t paeth_first_word(PaethPixel value) {
    return static_cast<std::uint32_t>(_mm_cvtsi128_si32(_mm_packus_epi16(value, paeth_zero())));
}
inline PaethPixel paeth_abs(PaethPixel value) {
    const auto sign = _mm_srai_epi16(value, 15);
    return _mm_sub_epi16(_mm_xor_si128(value, sign), sign);
}
inline PaethPixel paeth_choose(PaethPixel test, PaethPixel yes, PaethPixel no) {
    return _mm_or_si128(_mm_and_si128(test, yes), _mm_andnot_si128(test, no));
}
inline PaethPixel paeth_pixel(PaethPixel encoded, PaethPixel left, PaethPixel above, PaethPixel upper_left) {
    const auto a = _mm_sub_epi16(above, upper_left);
    const auto b = _mm_sub_epi16(left, upper_left);
    const auto pa = paeth_abs(a);
    const auto pb = paeth_abs(b);
    const auto pc = paeth_abs(_mm_add_epi16(a, b));
    const auto nearest_ab = paeth_choose(_mm_cmpgt_epi16(pa, pb), above, left);
    const auto predictor = paeth_choose(_mm_cmpgt_epi16(_mm_min_epi16(pa, pb), pc), upper_left, nearest_ab);
    return _mm_and_si128(_mm_add_epi16(encoded, predictor), _mm_set1_epi16(255));
}
#endif

template<unsigned Channels>
std::size_t unfilter_paeth(unsigned char* output, const unsigned char* input,
                           const unsigned char* previous, std::size_t bytes) {
    static_assert(Channels == 3 || Channels == 4);
    auto left = paeth_zero();
    auto upper_left = left;
    std::size_t i = 0;
    // RGB borrows a fourth input lane only within this row. That lane is
    // never output or used by any of the three independent predictors.
    for (; bytes - i >= 4; i += Channels) {
        const auto above = paeth_load(previous + i);
        left = paeth_pixel(paeth_load(input + i), left, above, upper_left);
        upper_left = above;
        const auto word = paeth_first_word(left);
        std::memcpy(output + i, &word, Channels);
    }
    return i;
}
}
#endif
