// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
namespace selenis::capacity {
// An explicit audit build retains the historical small budgets for contract
// fixtures that intentionally exhaust them. Production defaults are commercial.
#ifdef SELENIS_STRICT_CAPACITY_AUDIT
inline constexpr std::size_t programs=64, blocks=4096, labels=4096, saved_commands=4096;
inline constexpr std::size_t script_bytes=8*1024*1024, registry_bytes=16*1024*1024;
inline constexpr std::size_t entries=4096, variable_bytes=1024*1024, resource_files=4096;
inline constexpr std::size_t encoded_bytes=32*1024*1024, request_encoded_bytes=56*1024*1024;
inline constexpr std::size_t memory_payload=8*1024*1024;
#else
inline constexpr std::size_t programs=4096, blocks=262144, labels=65536, saved_commands=65536;
inline constexpr std::size_t script_bytes=64*1024*1024, registry_bytes=256*1024*1024;
inline constexpr std::size_t entries=65536, variable_bytes=32*1024*1024, resource_files=131072;
inline constexpr std::size_t encoded_bytes=128*1024*1024, request_encoded_bytes=128*1024*1024;
inline constexpr std::size_t memory_payload=64*1024*1024;
#endif
}
