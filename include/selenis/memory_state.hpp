// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "capacity_defaults.hpp"
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace selenis {
// Mode-0 framing and flat primitives only; no engine or Lua state snapshot.
struct MemoryStateLimits {
    static constexpr std::size_t maximum_payload_bytes = capacity::memory_payload;
    std::size_t payload_bytes = maximum_payload_bytes;
    std::size_t string_bytes = 1024 * 1024;
};

std::string wrap_flat_memory_payload(std::string_view payload,
                                     MemoryStateLimits limits = {});
std::string unwrap_flat_memory_payload(std::string_view envelope,
                                       MemoryStateLimits limits = {});

class FlatMemoryWriter {
public:
    explicit FlatMemoryWriter(MemoryStateLimits limits = {});
    void write_u8(std::uint8_t value);
    void write_u32(std::uint32_t value);
    void write_i32(std::int32_t value);
    void write_string(std::string_view value);
    std::string_view payload() const noexcept { return payload_; }
private:
    void reserve_additional(std::size_t bytes);
    MemoryStateLimits limits_;
    std::string payload_;
};

class FlatMemoryReader {
public:
    explicit FlatMemoryReader(std::string_view payload, MemoryStateLimits limits = {});
    std::uint8_t read_u8();
    std::uint32_t read_u32();
    std::int32_t read_i32();
    std::string read_string();
    std::size_t offset() const noexcept { return offset_; }
    std::size_t remaining() const noexcept { return payload_.size() - offset_; }
private:
    MemoryStateLimits limits_;
    std::string payload_;
    std::size_t offset_ = 0;
};
}
