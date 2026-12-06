// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/psb_resource_probe.hpp"
#include "selenis/serica_feature.hpp"

namespace selenis {
// Discovery uses mounted names and the winning provider's archive prefix.
// Model validation, decryption and texture admission belong to createEmoteLayer.
inline bool has_mounted_psb_emote(const Resources& resources) {
    if (!serica_available()) return false;
    return resources.any_indexed_file([&](std::string_view key) {
        if (!psb_resource_name(key)) return false;
        auto stream = resources.open(key);
        return stream && supported_psb_resource_header(*stream);
    });
}
} // namespace selenis

