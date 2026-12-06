// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/magic_paths.hpp"
#include "selenis/resources.hpp"
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
std::string alias_name(std::string_view name) {
    if (name.size() > MagicPaths::maximum_name_bytes || name.find_first_of("/\\") != name.npos)
        throw std::invalid_argument("magic path name must be a single component of 1..1024 bytes");
    return resource_key(name);
}
}
void MagicPaths::set(std::string_view name, std::string_view target) {
    auto key = alias_name(name);
    if (target.empty()) { paths_.erase(key); return; }
    std::string value;
    if (save_data_path_ && save_data_path_->names_directory(target)) {
        value = save_data_path_->directory().empty() ? "." : save_data_path_->directory();
    } else {
        auto mapped = save_data_path_ ? save_data_path_->map_script_file(target) : std::nullopt;
        value = mapped ? std::move(*mapped) : resource_key(target);
    }
    if (!paths_.count(key) && paths_.size() == maximum_aliases)
        throw std::length_error("magic path alias count limit exceeded");
    paths_.insert_or_assign(std::move(key), std::move(value));
}
MagicPaths::Snapshot MagicPaths::snapshot() const {
    return paths_;
}
void MagicPaths::restore_snapshot(const Snapshot& snapshot) {
    if (snapshot.size() > maximum_aliases)
        throw std::length_error("magic path alias count limit exceeded");
    Snapshot next;
    for (const auto& entry : snapshot) {
        auto name = alias_name(entry.first);
        if (entry.second.empty())
            throw std::invalid_argument("magic path snapshot cannot store an empty target");
        auto target = entry.second == "." && save_data_path_ && save_data_path_->directory().empty()
            ? entry.second : resource_key(entry.second);
        if (!next.emplace(std::move(name), std::move(target)).second)
            throw std::invalid_argument("magic path snapshot aliases normalize to the same name");
    }
    paths_.swap(next);
}
void MagicPaths::swap(MagicPaths& other) noexcept {
    paths_.swap(other.paths_);
}
std::optional<std::string> MagicPaths::resolve(std::string_view path) const {
    if (save_data_path_)
        if (auto mapped = save_data_path_->map_script_file(path)) return mapped;
    if (path.empty() || path.front() != ':') return resource_key(path);
    if (path.size() > 1024) throw std::invalid_argument("resource path must be from 1 to 1024 bytes");
    const auto end = path.find_first_of("/\\", 1);
    const auto name = alias_name(path.substr(1, end == path.npos ? path.size() - 1 : end - 1));
    const auto suffix = end == path.npos ? std::string_view{} : path.substr(end);
    // Invalid suffixes are rejected even when the alias is not registered.
    if (!suffix.empty()) resource_key(suffix.substr(1));
    const auto found = paths_.find(name);
    if (found == paths_.end()) return std::nullopt;
    if (found->second == ".") return suffix.empty() ? std::nullopt : std::optional<std::string>(resource_key(suffix.substr(1)));
    return resource_key(found->second + std::string(suffix));
}
}
