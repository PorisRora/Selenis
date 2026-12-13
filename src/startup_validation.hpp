// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/system_configuration.hpp"

namespace selenis::detail {
struct StartupIssue {
    const char* field;
    const char* message;
    bool missing_consumer = false;
};

// The host selects the section once. Check the effective typed values, in
// Runtime admission order, without reading the INI again or executing BOOT.
inline StartupIssue startup_issue(const SystemIniConfiguration& c, bool supports_side_cut) noexcept {
    if (c.boot.empty())
        return {"BOOT", "startup BOOT must select a nonempty mounted script"};
    if (c.width < 0 || c.height < 0 || ((c.width == 0) != (c.height == 0)))
        return {"WIDTH/HEIGHT", "startup dimensions require two positive values or two native-default zeros"};
    if ((c.side_cut && !supports_side_cut) || !c.side_picture.empty() || c.power_saving != 0 || c.no_save) {
        const char* field = c.side_cut && !supports_side_cut ? "SIDECUT" :
            !c.side_picture.empty() ? "SIDE_PICTURE" : c.power_saving ? "POWER_SAVING" : "NO_SAVE";
        return {field, "startup side presentation, power saving and NO_SAVE require unsupported host consumers", true};
    }
    if (c.surface_cache_size < 0 || c.font_cache_size <= 0)
        return {c.surface_cache_size < 0 ? "SURFACE_CACHE_SIZE" : "FONT_CACHE_SIZE",
                "startup cache budgets require nonnegative Surface and positive Font capacity"};
    if ((c.debug_mode != 0 && c.debug_mode != 1) || c.debug_level < 0 || c.debug_level > 3)
        return {c.debug_mode != 0 && c.debug_mode != 1 ? "DEBUG_MODE" : "DEBUG_LEVEL",
                "startup debug supports mode 0/1 and levels 0..3"};
    return {nullptr, nullptr};
}
} // namespace selenis::detail
