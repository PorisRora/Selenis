// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "capacity_defaults.hpp"
#include "portable_script.hpp"
#include <string_view>

namespace selenis {
// Original, little-endian Script-domain framing. Independent of native save
// layout and the outer Slot envelope. No checksum: the Slot owns integrity.
struct PortableScriptWireLimits {
    static constexpr std::size_t maximum_wire_bytes = capacity::registry_bytes * 2;
    std::size_t wire_bytes = maximum_wire_bytes;
    PortableScriptLimits state;
};
// Both budgets apply independently. Unsupported producers remain rejected by
// portable_script_payload_bytes; this codec does not broaden that DTO contract.
std::string encode_portable_script_state(const PortableScriptState& state,
    PortableScriptWireLimits limits = {});
// Complete borrowed-view preflight precedes all owning DTO allocations. The
// caller must keep input immutable for this call. No registry/IO/live mutation.
// Program/sound bindings and cross-domain clock/typed-bank agreement still
// belong to the owning Runtime after it has decoded every required domain.
PortableScriptState decode_portable_script_state(std::string_view bytes,
    PortableScriptWireLimits limits = {});
std::string encode_portable_script_state(const PortableScriptState&,
    const PortableScriptResidentValues&, PortableScriptWireLimits = {});
PortableScriptState decode_portable_script_state(std::string_view,
    const PortableScriptResidentValues&, PortableScriptWireLimits = {});
}
