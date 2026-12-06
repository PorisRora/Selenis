// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace selenis {
// Select once at an owning parser/runtime boundary; never infer from the bytes.
// This policy covers identifiers only, not text values, IET grammar or paths.
enum class IdentifierPolicy {
    strict_utf8,
    bounded_bytes
};
}
