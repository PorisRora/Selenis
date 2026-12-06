// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace selenis {
// The game sees the configured spelling. All filesystem operations go through
// the selected store, including when that spelling is an absolute native path.
class SaveDataPath {
public:
    static SaveDataPath select(const std::filesystem::path& store_root, std::string configured);
    // An absolute directory supplied by the host is its explicit writable grant.
    // Relative directories are anchored to the app's own per-game root.
    static SaveDataPath from_host(const std::filesystem::path& default_root, std::string configured);
    const std::filesystem::path& store_root() const noexcept { return root_; }
    const std::string& script_path() const noexcept { return script_; }
    const std::string& directory() const noexcept { return key_; }
    std::string file(std::string_view relative) const;
    bool names_directory(std::string_view path) const noexcept;
    std::optional<std::string> map_script_file(std::string_view path) const;
private:
    SaveDataPath() = default;
    std::string script_, prefix_, key_;
    std::filesystem::path root_;
};
}
