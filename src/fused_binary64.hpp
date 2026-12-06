// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace selenis {
namespace detail {
namespace fused_binary64_impl {

static_assert(sizeof(double) == sizeof(std::uint64_t)
    && std::numeric_limits<double>::is_iec559
    && std::numeric_limits<double>::radix == 2
    && std::numeric_limits<double>::digits == 53
    && std::numeric_limits<double>::min_exponent == -1021
    && std::numeric_limits<double>::max_exponent == 1024,
    "fused_binary64_nearest requires IEEE binary64 double");

constexpr std::uint64_t sign_mask = std::uint64_t{1} << 63;
constexpr std::uint64_t fraction_mask = (std::uint64_t{1} << 52) - 1;
constexpr std::uint64_t infinity_bits = std::uint64_t{0x7ff} << 52;

inline double from_bits(std::uint64_t bits) noexcept {
    double value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

struct Finite {
    std::uint64_t significand;
    int exponent;
    bool negative;
};

inline Finite decode(double value) {
    std::uint64_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    const auto field = static_cast<unsigned>((bits >> 52) & 0x7ff);
    if (field == 0x7ff)
        throw std::invalid_argument("fused binary64 requires finite operands");
    const auto fraction = bits & fraction_mask;
    // Both normal and subnormal values are exact integers times a power of two.
    return {field ? fraction | (std::uint64_t{1} << 52) : fraction,
            field ? static_cast<int>(field) - 1075 : -1074,
            (bits & sign_mask) != 0};
}

struct Product {
    std::uint64_t low, high;
};

inline Product multiply(std::uint64_t a, std::uint64_t b) noexcept {
    const auto a_low = a & 0xffffffff;
    const auto b_low = b & 0xffffffff;
    const auto a_high = a >> 32;
    const auto b_high = b >> 32;
    const auto low_product = a_low * b_low;
    // Each high half has at most 21 bits. The cross sum has at most 54,
    // so every multiplication and this sum fit in uint64_t.
    const auto cross = a_low * b_high + a_high * b_low;
    const auto low = low_product + (cross << 32);
    const auto high = a_high * b_high + (cross >> 32)
        + static_cast<std::uint64_t>(low < low_product);
    return {low, high};
}

// For nonzero finite inputs, significands have at most 53 bits and exponents
// range from -1074 to 971. The product has at most 106 bits at exponent
// [-2148,1942]. At the smaller product/addend exponent, the product occupies
// at most 3016+106=3122 bits and the addend at most 3119+53=3172 bits.
// Even allowing one carry, 50*64=3200 bits suffice. Zero operands do not
// constrain the common exponent. All arithmetic loops use the occupied length.
struct Magnitude {
    std::array<std::uint64_t, 50> words{};
    std::size_t used = 0;

    void insert_word(std::uint64_t word, unsigned shift) noexcept {
        if (!word) return;
        const auto index = static_cast<std::size_t>(shift / 64);
        const auto offset = shift % 64;
        words[index] |= word << offset;
        if (used < index + 1) used = index + 1;
        if (offset) {
            const auto tail = word >> (64 - offset);
            if (tail) {
                words[index + 1] |= tail;
                if (used < index + 2) used = index + 2;
            }
        }
    }

    void assign(Product value, unsigned shift) noexcept {
        // Called once on a zero-initialized magnitude. These source words
        // occupy disjoint bit ranges, including where their limbs overlap.
        insert_word(value.low, shift);
        insert_word(value.high, shift + 64);
        trim();
    }

    void trim() noexcept {
        while (used && words[used - 1] == 0) --used;
    }

    int compare(const Magnitude& other) const noexcept {
        if (used != other.used) return used < other.used ? -1 : 1;
        for (std::size_t i = used; i != 0; --i)
            if (words[i - 1] != other.words[i - 1])
                return words[i - 1] < other.words[i - 1] ? -1 : 1;
        return 0;
    }

    void add(const Magnitude& other) noexcept {
        const auto length = used > other.used ? used : other.used;
        std::uint64_t carry = 0;
        for (std::size_t i = 0; i < length; ++i) {
            const auto left = words[i];
            const auto right = i < other.used ? other.words[i] : 0;
            const auto sum = left + right;
            const auto value = sum + carry;
            carry = static_cast<std::uint64_t>(sum < left || value < sum);
            words[i] = value;
        }
        used = length;
        if (carry) words[used++] = carry; // The 3173-bit bound includes this carry.
    }

    void subtract(const Magnitude& other) noexcept {
        // compare() has established *this >= other.
        std::uint64_t borrow = 0;
        for (std::size_t i = 0; i < used; ++i) {
            const auto left = words[i];
            const auto right = i < other.used ? other.words[i] : 0;
            const auto difference = left - right;
            const auto value = difference - borrow;
            borrow = static_cast<std::uint64_t>(left < right || difference < borrow);
            words[i] = value;
        }
        trim();
    }

    unsigned bit_length() const noexcept {
        // The caller excludes zero before requesting its leading position.
        auto word = words[used - 1];
        unsigned leading = 0;
        for (unsigned step = 32; step != 0; step /= 2) {
            if (word >> step) {
                word >>= step;
                leading += step;
            }
        }
        return static_cast<unsigned>((used - 1) * 64) + leading + 1;
    }

    bool bit(unsigned position) const noexcept {
        const auto index = static_cast<std::size_t>(position / 64);
        return index < used && ((words[index] >> (position % 64)) & 1) != 0;
    }

    bool any_below(unsigned count) const noexcept {
        const auto full = static_cast<std::size_t>(count / 64);
        const auto length = full < used ? full : used;
        for (std::size_t i = 0; i < length; ++i)
            if (words[i]) return true;
        const auto remainder = count % 64;
        return remainder && full < used
            && (words[full] & ((std::uint64_t{1} << remainder) - 1)) != 0;
    }

    std::uint64_t right_low(unsigned shift) const noexcept {
        const auto index = static_cast<std::size_t>(shift / 64);
        if (index >= used) return 0;
        const auto offset = shift % 64;
        auto result = words[index] >> offset;
        if (offset && index + 1 < used)
            result |= words[index + 1] << (64 - offset);
        return result;
    }
};

inline double rounded(const Magnitude& value, int exponent, bool negative) noexcept {
    const auto sign = negative ? sign_mask : 0;
    int top = exponent + static_cast<int>(value.bit_length()) - 1;
    if (top > 1023) return from_bits(sign | infinity_bits);

    // Normal results retain 53 bits. Subnormal results use the fixed 2^-1074
    // lattice, avoiding a normal rounding followed by a second underflow round.
    const int quantum = top >= -1022 ? top - 52 : -1074;
    const int shift = quantum - exponent;
    std::uint64_t significand;
    if (shift > 0) {
        const auto discarded = static_cast<unsigned>(shift);
        significand = value.right_low(discarded);
        const bool guard = value.bit(discarded - 1);
        const bool sticky = value.any_below(discarded - 1);
        if (guard && (sticky || (significand & 1))) ++significand;
    } else {
        // A negative shift can be at most 52; the exact result then fits in
        // one word with at most 53 retained bits. No discarded tail exists.
        significand = value.words[0] << static_cast<unsigned>(-shift);
    }
    if (top < -1022)
        // A carry to bit 52 encodes the smallest normal directly. A rounded
        // zero retains the sign of the nonzero exact value, including -0.
        return from_bits(sign | significand);

    if (significand == (std::uint64_t{1} << 53)) {
        significand >>= 1;
        ++top;
    }
    if (top > 1023) return from_bits(sign | infinity_bits);
    const auto field = static_cast<std::uint64_t>(top + 1023);
    return from_bits(sign | (field << 52) | (significand & fraction_mask));
}

} // namespace fused_binary64_impl

// Exact finite binary64 a*b+c with one nearest/ties-even rounding. This is an
// internal arithmetic contract: no C floating-point exception flags or alternate
// rounding modes are emulated. Finite-input overflow returns signed infinity;
// any NaN/infinity input is explicitly rejected. The finite path allocates no
// dynamic storage and uses no floating-point intermediate, CPU FMA or long double.
inline double fused_binary64_nearest(double a, double b, double c) {
    using namespace fused_binary64_impl;
    const auto left = decode(a);
    const auto right = decode(b);
    const auto addend = decode(c);
    const bool product_negative = left.negative != right.negative;
    if (!left.significand || !right.significand) {
        if (addend.significand) return c;
        // RNE preserves a negative zero only when both zero terms are negative.
        return from_bits(product_negative && addend.negative ? sign_mask : 0);
    }

    const int product_exponent = left.exponent + right.exponent;
    const int common = addend.significand && addend.exponent < product_exponent
        ? addend.exponent : product_exponent;
    Magnitude product;
    product.assign(multiply(left.significand, right.significand),
        static_cast<unsigned>(product_exponent - common));
    if (!addend.significand) return rounded(product, common, product_negative);

    Magnitude addition;
    addition.assign({addend.significand, 0}, static_cast<unsigned>(addend.exponent - common));
    if (product_negative == addend.negative) {
        product.add(addition);
        return rounded(product, common, product_negative);
    }
    const int order = product.compare(addition);
    if (order == 0) return from_bits(0); // Exact cancellation is +0 under RNE.
    if (order > 0) {
        product.subtract(addition);
        return rounded(product, common, product_negative);
    }
    addition.subtract(product);
    return rounded(addition, common, addend.negative);
}

} // namespace detail
} // namespace selenis
