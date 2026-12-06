// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/resources.hpp"

namespace selenis::detail {
void validate_limits(const ResourceLimits& limits);
std::string read_snapshot_file(const std::filesystem::path& path, std::size_t limit);
}
