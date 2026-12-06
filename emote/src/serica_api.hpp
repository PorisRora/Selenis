// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "serica/runtime_api.hpp"

namespace selenis {
const serica::RuntimeApiV1* optional_serica_api() noexcept;
const serica::RuntimeApiV1& require_serica_api();
}
