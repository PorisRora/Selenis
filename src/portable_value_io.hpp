// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

namespace selenis::portable_detail {
class ValueSize {
public:
    explicit ValueSize(std::size_t limit) : limit_(limit) {}
    void number(std::uint64_t, unsigned bytes) { add(bytes); }
    void real(double) { add(8); }
    void scalar(float) { add(4); }
    void text(std::string_view bytes) { add(4); add(bytes.size()); }
    std::size_t size() const noexcept { return total_; }
private:
    void add(std::size_t size) {
        if (size > limit_ - total_) throw std::length_error("portable value payload budget exceeded");
        total_ += size;
    }
    std::size_t limit_, total_ = 0;
};
class ValueWriter {
public:
    explicit ValueWriter(std::size_t bytes) { bytes_.reserve(bytes); }
    void number(std::uint64_t value, unsigned count) {
        for (unsigned i = 0; i < count; ++i) bytes_.push_back(static_cast<char>(value >> (8 * i)));
    }
    void real(double value) {
        static_assert(sizeof(double) == 8 && std::numeric_limits<double>::is_iec559);
        std::uint64_t bits; std::memcpy(&bits, &value, sizeof(bits)); number(bits, 8);
    }
    void scalar(float value) {
        static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
        std::uint32_t bits; std::memcpy(&bits, &value, sizeof(bits)); number(bits, 4);
    }
    void text(std::string_view bytes) { number(bytes.size(), 4); bytes_.append(bytes); }
    std::string finish() && { return std::move(bytes_); }
private:
    std::string bytes_;
};
class ValueReader {
public:
    explicit ValueReader(std::string_view bytes) : bytes_(bytes) {}
    std::uint64_t number(unsigned count) {
        const auto bytes = take(count); std::uint64_t value = 0;
        for (unsigned i = 0; i < count; ++i)
            value |= std::uint64_t(static_cast<unsigned char>(bytes[i])) << (8 * i);
        return value;
    }
    std::int32_t integer() {
        const auto bits = number(4);
        const auto value = bits > INT32_MAX ? std::int64_t(bits) - INT64_C(0x100000000) : std::int64_t(bits);
        return static_cast<std::int32_t>(value);
    }
    bool boolean() {
        const auto value = number(1);
        if (value > 1) throw std::invalid_argument("portable value boolean is not zero or one");
        return value != 0;
    }
    double real() { auto bits = number(8); double value; std::memcpy(&value, &bits, sizeof(value)); return value; }
    float scalar() {
        auto bits = static_cast<std::uint32_t>(number(4)); float value;
        std::memcpy(&value, &bits, sizeof(value)); return value;
    }
    std::string_view text(std::size_t maximum) {
        const auto size = number(4);
        if (size > maximum) throw std::length_error("portable value text length exceeds its field budget");
        return take(size);
    }
    std::string_view take(std::uint64_t count) {
        if (count > bytes_.size() - offset_) throw std::invalid_argument("truncated portable value payload");
        const auto result = bytes_.substr(offset_, static_cast<std::size_t>(count));
        offset_ += static_cast<std::size_t>(count); return result;
    }
    std::size_t remaining() const noexcept { return bytes_.size() - offset_; }
private:
    std::string_view bytes_; std::size_t offset_ = 0;
};
} // namespace selenis::portable_detail
