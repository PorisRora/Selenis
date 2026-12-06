// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/slot_store.hpp"
#include "selenis/save_data_path.hpp"
#include "selenis/native_bow_serializer.hpp"
#include <algorithm>
#include <stdexcept>
#include <utility>

namespace selenis {
SaveDataPath SaveDataPath::select(const std::filesystem::path& store_root, std::string configured) {
    if (configured.empty() || configured.size() > 1024 ||
        configured.find('\0') != std::string::npos || !store_root.is_absolute())
        throw std::invalid_argument("SaveDataPath requires an owned absolute root and a nonempty directory");
    SaveDataPath result;
    result.root_ = store_root;
    result.script_ = std::move(configured);
    result.prefix_ = result.script_;
    std::replace(result.prefix_.begin(), result.prefix_.end(), '\\', '/');
    while (result.prefix_.size() > 1 && result.prefix_.back() == '/') result.prefix_.pop_back();
    auto selected = std::filesystem::u8path(result.prefix_);
    for (const auto& part : selected)
        if (part == "..") throw std::invalid_argument("SaveDataPath cannot traverse a parent directory");
    selected = selected.lexically_normal();
    if (selected == ".") return result;
    if (selected.has_root_name() && !selected.is_absolute())
        throw std::invalid_argument("drive-relative SaveDataPath is ambiguous");
    if (selected.is_absolute()) {
        const auto relative = selected.lexically_relative(store_root.lexically_normal());
        if (relative.empty() || *relative.begin() == "..")
            throw std::invalid_argument("SaveDataPath is outside the host's writable store");
        if (relative == ".") return result;
        selected = relative;
    }
    if (!selected.has_filename()) selected = selected.parent_path();
    result.key_ = IsolatedFileStore::key(selected.generic_u8string());
    return result;
}

SaveDataPath SaveDataPath::from_host(const std::filesystem::path& default_root, std::string configured) {
    auto spelling = configured;
    std::replace(spelling.begin(), spelling.end(), '\\', '/');
    const auto requested = std::filesystem::u8path(spelling);
    auto root = default_root;
    if (requested.is_absolute()) {
        root = requested.lexically_normal();
        if (!root.has_filename()) root = root.parent_path();
        if (root == root.root_path()) throw std::invalid_argument("SaveDataPath cannot select a whole volume");
    }
    return select(root, std::move(configured));
}

std::string SaveDataPath::file(std::string_view relative) const {
    const auto member = IsolatedFileStore::key(relative);
    return key_.empty() ? member : IsolatedFileStore::key(key_ + '/' + member);
}

bool SaveDataPath::names_directory(std::string_view path) const noexcept {
    while (path.size() > 1 && (path.back() == '/' || path.back() == '\\')) path.remove_suffix(1);
    if (path.size() != prefix_.size()) return false;
    for (std::size_t i = 0; i < prefix_.size(); ++i)
        if (path[i] != prefix_[i] && !(prefix_[i] == '/' && path[i] == '\\')) return false;
    return true;
}

std::optional<std::string> SaveDataPath::map_script_file(std::string_view path) const {
    if (path.size() <= prefix_.size()) return std::nullopt;
    const auto separator = [](char ch) { return ch == '/' || ch == '\\'; };
    if (!separator(path[prefix_.size()]) || !names_directory(path.substr(0, prefix_.size()))) return std::nullopt;
    auto suffix = path.substr(prefix_.size()+1);
    // Games may append a slash to a configured directory which already ends in one.
    if (!suffix.empty() && separator(suffix.front()) && separator(script_.back())) suffix.remove_prefix(1);
    return file(suffix);
}

StorySlotStore::StorySlotStore(std::shared_ptr<IsolatedFileStore> store,
    std::string slot_namespace, SlotLimits limits, bool selected_directory)
    : store_(std::move(store)), namespace_(std::move(slot_namespace)), limits_(limits), selected_directory_(selected_directory) {
    if (!store_) throw std::invalid_argument("story slots require an explicit owned store");
    if (!(selected_directory_ && namespace_.empty()) && IsolatedFileStore::key(namespace_) != namespace_)
        throw std::invalid_argument("story slot namespace must be a canonical portable key");
    limits_.container_bytes = std::min(limits_.container_bytes, store_->limits().max_file_bytes);
    if (!limits_.container_bytes || !limits_.slot_name_bytes)
        throw std::invalid_argument("story slot budget is unavailable");
}
std::string StorySlotStore::key(std::string_view name) const {
    if (name.empty() || name.size() > limits_.slot_name_bytes || IsolatedFileStore::key(name) != name)
        throw std::invalid_argument("story slot name must be an admitted canonical portable key");
    constexpr std::string_view reserved = "screenshots";
    const auto top = name.substr(0, name.find('/'));
    if (top.size() == reserved.size() && std::equal(reserved.begin(), reserved.end(), top.begin(),
        [](char expected, char actual) {
            if (actual >= 'A' && actual <= 'Z') actual = static_cast<char>(actual - 'A' + 'a');
            return expected == actual;
        }))
        throw std::invalid_argument("top-level screenshots namespace is reserved for independent captures");
    return namespace_.empty() ? std::string(name) : IsolatedFileStore::key(namespace_ + '/' + std::string(name));
}
std::optional<std::string> StorySlotStore::read(std::string_view name, std::size_t max_bytes) const {
    const auto limit = std::min(limits_.container_bytes, max_bytes);
    auto bytes = store_->read_bounded(key(name), limit);
    if (bytes && !is_native_bow_magic(*bytes, "BOWS"))
        throw std::invalid_argument("story slot requires BOWS v1003");
    return bytes;
}
void StorySlotStore::publish(std::string_view slot_name, std::string bytes) {
    const auto primary_key = key(slot_name);
    if (bytes.size() > limits_.container_bytes)
        throw std::length_error("native BOWS slot exceeds its file budget");
    if (!is_native_bow_magic(bytes, "BOWS")) {
        throw std::invalid_argument("native BOWS slot bytes lack BOWS v1003 header");
    }
    (void)decode_bow_archive(bytes, "BOWS");
    store_->replace(primary_key, std::move(bytes));
}
} // namespace selenis
