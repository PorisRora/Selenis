// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/save_data_path.hpp"
#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace selenis {
// One instance belongs to each Runtime. Native global-state parity is not claimed.
class MagicPaths {
public:
    using Snapshot = std::map<std::string, std::string>;
    static constexpr std::size_t maximum_aliases = 128;
    // Alias names share the resource-key byte budget; complete queries include ':'.
    static constexpr std::size_t maximum_name_bytes = 1024;
    void set(std::string_view name, std::string_view target);
    void set_save_data_path(const SaveDataPath& value) { save_data_path_ = value; }
    std::optional<std::string> resolve(std::string_view path) const;
    std::size_t size() const noexcept { return paths_.size(); }
    Snapshot snapshot() const;
    // Uses the same key normalization as set; invalid targets reject the entire
    // candidate. An empty target is not a stored alias value.
    void restore_snapshot(const Snapshot& snapshot);
    void swap(MagicPaths& other) noexcept;
    friend void swap(MagicPaths& left, MagicPaths& right) noexcept { left.swap(right); }
private:
    Snapshot paths_;
    std::optional<SaveDataPath> save_data_path_;
};
}
