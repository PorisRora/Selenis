// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace selenis::detail {
// E-35/Rev3294 CVariant: the nonempty gate uses stored length, then
// IsNumerical scans the C prefix. This is separate from GetInteger.
inline bool variant_string_is_numerical(std::string_view stored) noexcept {
    if (stored.empty()) return false;
    auto text = stored.substr(0, stored.find('\0'));
    unsigned base = 10;
    if (text.size() >= 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        base = 16;
        text.remove_prefix(2);
    } else if (!text.empty() && text.front() == '-') text.remove_prefix(1);
    for (const unsigned char byte : text) {
        if (byte >= '0' && byte <= '9') continue;
        if (base == 16 && ((byte >= 'a' && byte <= 'f') || (byte >= 'A' && byte <= 'F'))) continue;
        return false;
    }
    return true;
}

inline std::int32_t variant_low_integer(std::uint64_t magnitude, bool negative) noexcept {
    auto low = static_cast<std::uint32_t>(magnitude);
    if (negative) low = std::uint32_t{0} - low;
    return low <= 2147483647u ? static_cast<std::int32_t>(low)
        : static_cast<std::int32_t>(static_cast<std::int64_t>(low) - 4294967296LL);
}

// Original bounded conversion for the evidenced ASCII strtoul subdomain.
// Select base from the original first two bytes, not after whitespace/sign.
// No libc call, locale inference, errno policy or native conversion-cache ABI.
inline std::int32_t variant_string_integer(std::string_view stored) {
    auto text = stored.substr(0, stored.find('\0'));
    const unsigned base = text.size() >= 2 && text[0] == '0'
        && (text[1] == 'x' || text[1] == 'X') ? 16u : 10u;
    const auto whitespace = [](unsigned char byte) noexcept {
        return byte == ' ' || byte == '\t' || byte == '\n' || byte == '\r'
            || byte == '\f' || byte == '\v';
    };
    while (!text.empty() && whitespace(static_cast<unsigned char>(text.front()))) text.remove_prefix(1);
    bool negative = false;
    if (!text.empty() && (text.front() == '-' || text.front() == '+')) {
        negative = text.front() == '-';
        text.remove_prefix(1);
    }
    if (base == 16 && text.size() >= 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X'))
        text.remove_prefix(2);
    std::uint64_t magnitude = 0;
    for (const unsigned char byte : text) {
        unsigned digit;
        if (byte >= '0' && byte <= '9') digit = byte - '0';
        else if (base == 16 && byte >= 'a' && byte <= 'f') digit = byte - 'a' + 10;
        else if (base == 16 && byte >= 'A' && byte <= 'F') digit = byte - 'A' + 10;
        else {
            if (byte >= 0x80)
                throw std::invalid_argument("variant Integer conversion has unverified non-ASCII/locale input");
            break;
        }
        if (magnitude > (std::numeric_limits<std::uint64_t>::max() - digit) / base)
            throw std::out_of_range("variant Integer conversion exceeds bounded uint64 magnitude");
        magnitude = magnitude * base + digit;
    }
    return variant_low_integer(magnitude, negative);
}
} // namespace selenis::detail
