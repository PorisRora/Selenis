// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/memory_state.hpp"
#include <stdexcept>

namespace selenis {
namespace {
constexpr std::size_t directory_bytes = 16;

MemoryStateLimits validate_limits(MemoryStateLimits limits) {
    if (!limits.payload_bytes || limits.payload_bytes > MemoryStateLimits::maximum_payload_bytes ||
        !limits.string_bytes || limits.string_bytes > limits.payload_bytes)
        throw std::invalid_argument("invalid memory-state limits");
    return limits;
}

std::string_view validate_payload(std::string_view payload, MemoryStateLimits limits) {
    if (payload.size() > limits.payload_bytes)
        throw std::length_error("memory-state payload exceeds byte budget");
    return payload;
}

std::uint32_t read_word(std::string_view bytes, std::size_t offset) {
    if (offset > bytes.size() || bytes.size() - offset < 4)
        throw std::invalid_argument("truncated memory-state word");
    std::uint32_t value = 0;
    for (unsigned i = 0; i != 4; ++i)
        value |= static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + i])) << (8 * i);
    return value;
}

void append_word(std::string& bytes, std::uint32_t value) {
    for (unsigned i = 0; i != 4; ++i)
        bytes.push_back(static_cast<char>((value >> (8 * i)) & 0xffu));
}
}

std::string wrap_flat_memory_payload(std::string_view payload, MemoryStateLimits limits) {
    limits = validate_limits(limits);
    validate_payload(payload, limits);
    std::string result(payload);
    result.reserve(payload.size() + directory_bytes);
    append_word(result, 1); // One root frame at byte zero, without named fields.
    append_word(result, 0);
    append_word(result, 0);
    append_word(result, static_cast<std::uint32_t>(payload.size()));
    return result;
}

std::string unwrap_flat_memory_payload(std::string_view envelope, MemoryStateLimits limits) {
    limits = validate_limits(limits);
    if (envelope.size() < directory_bytes)
        throw std::invalid_argument("truncated flat memory-state directory");
    if (envelope.size() - directory_bytes > limits.payload_bytes)
        throw std::length_error("memory-state envelope exceeds byte budget");
    const auto position = static_cast<std::size_t>(read_word(envelope, envelope.size() - 4));
    if (position != envelope.size() - directory_bytes)
        throw std::invalid_argument("unsupported flat memory-state directory position");
    if (read_word(envelope, position) != 1 || read_word(envelope, position + 4) != 0 ||
        read_word(envelope, position + 8) != 0)
        throw std::invalid_argument("unsupported memory-state frame or named fields");
    return std::string(envelope.substr(0, position));
}

FlatMemoryWriter::FlatMemoryWriter(MemoryStateLimits limits) : limits_(validate_limits(limits)) {}

void FlatMemoryWriter::reserve_additional(std::size_t bytes) {
    if (bytes > limits_.payload_bytes - payload_.size())
        throw std::length_error("memory-state writer exceeds byte budget");
    payload_.reserve(payload_.size() + bytes);
}

void FlatMemoryWriter::write_u8(std::uint8_t value) {
    reserve_additional(1);
    payload_.push_back(static_cast<char>(value));
}

void FlatMemoryWriter::write_u32(std::uint32_t value) {
    reserve_additional(4);
    append_word(payload_, value);
}

void FlatMemoryWriter::write_i32(std::int32_t value) {
    write_u32(static_cast<std::uint32_t>(value));
}

void FlatMemoryWriter::write_string(std::string_view value) {
    if (value.size() > limits_.string_bytes)
        throw std::length_error("memory-state string exceeds byte budget");
    if (value.size() > limits_.payload_bytes - payload_.size() ||
        limits_.payload_bytes - payload_.size() - value.size() < 4)
        throw std::length_error("memory-state writer exceeds byte budget");
    // The supplied view may borrow this writer's payload and survive its growth.
    const std::string owned(value);
    reserve_additional(4 + owned.size());
    append_word(payload_, static_cast<std::uint32_t>(owned.size()));
    payload_.append(owned);
}

FlatMemoryReader::FlatMemoryReader(std::string_view payload, MemoryStateLimits limits)
    : limits_(validate_limits(limits)), payload_(validate_payload(payload, limits_)) {}

std::uint8_t FlatMemoryReader::read_u8() {
    if (!remaining()) throw std::invalid_argument("truncated memory-state byte");
    return static_cast<std::uint8_t>(static_cast<unsigned char>(payload_[offset_++]));
}

std::uint32_t FlatMemoryReader::read_u32() {
    const auto value = read_word(payload_, offset_);
    offset_ += 4;
    return value;
}

std::int32_t FlatMemoryReader::read_i32() {
    const auto value = read_u32();
    const auto signed_value = value <= 0x7fffffffu ? static_cast<std::int64_t>(value)
                                                : static_cast<std::int64_t>(value) - 0x100000000LL;
    return static_cast<std::int32_t>(signed_value);
}

std::string FlatMemoryReader::read_string() {
    const auto length = static_cast<std::size_t>(read_word(payload_, offset_));
    if (length > limits_.string_bytes)
        throw std::length_error("memory-state string exceeds byte budget");
    if (length > remaining() - 4)
        throw std::invalid_argument("truncated memory-state string");
    std::string value(payload_.data() + offset_ + 4, length);
    offset_ += 4 + length;
    return value;
}
}
