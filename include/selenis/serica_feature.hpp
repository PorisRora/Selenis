// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#ifndef SELENIS_HAS_SERICA
#define SELENIS_HAS_SERICA 1
#endif

namespace selenis {
inline constexpr bool serica_compiled = SELENIS_HAS_SERICA != 0;
#if SELENIS_HAS_SERICA
bool serica_available() noexcept;
const char* serica_provider_status() noexcept;
#else
inline bool serica_available() noexcept { return false; }
inline const char* serica_provider_status() noexcept { return "not built"; }
#endif
}
