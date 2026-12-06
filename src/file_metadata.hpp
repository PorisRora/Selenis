// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <cerrno>
#include <sys/stat.h>

namespace selenis::detail {
// Only a provider's already-validated, explicitly owned physical path may
// reach this mechanism. Namespace selection remains the provider's duty.
inline std::optional<std::int64_t> file_modification_time(const std::filesystem::path& path) {
#ifdef _WIN32
    struct _stat64 data{};
    const auto status = _wstat64(path.c_str(), &data);
#else
    struct stat data{};
    const auto status = ::stat(path.c_str(), &data);
#endif
    if (status != 0) {
        if (errno == ENOENT || errno == ENOTDIR) return std::nullopt;
        throw std::runtime_error("resource file timestamp query failed");
    }
    return static_cast<std::int64_t>(data.st_mtime);
}
}
