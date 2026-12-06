// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <string_view>

#ifndef SELENIS_HAS_SERICA
#define SELENIS_HAS_SERICA 1
#endif

namespace selenis {
inline constexpr bool serica_compiled = SELENIS_HAS_SERICA != 0;
#if SELENIS_HAS_SERICA
bool serica_available() noexcept;
const char* serica_provider_status() noexcept;
// True only when the host explicitly disabled runtime loading via
// configure_serica_library_path("") (never triggers dlopen).
bool serica_explicitly_disabled() noexcept;
// Configure an explicit absolute path for runtime-loaded libserica.so (Android),
// or pass an empty string to explicitly disable runtime loading.
// Returns true if accepted (or idempotent against the already-loaded path).
bool configure_serica_library_path(std::string_view path) noexcept;
// Restore automatic discovery (sibling directory of libselenis_android.so, then
// default linker namespace) if Serica has not been loaded yet.
bool reset_serica_library_path() noexcept;
#else
inline bool serica_available() noexcept { return false; }
inline const char* serica_provider_status() noexcept { return "not built"; }
inline bool serica_explicitly_disabled() noexcept { return false; }
inline bool configure_serica_library_path(std::string_view) noexcept { return false; }
inline bool reset_serica_library_path() noexcept { return false; }
#endif
}
