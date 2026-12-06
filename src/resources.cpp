// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/resources.hpp"
#include "selenis/resource_file.hpp"
#include "resource_io.hpp"
#include "resource_stream.hpp"
#include <algorithm>
#include <fstream>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace detail {
void validate_limits(const ResourceLimits& limits) {
    if (!limits.max_file_bytes || !limits.max_total_bytes || !limits.max_files)
        throw std::invalid_argument("resource limits must be positive");
}
std::string read_snapshot_file(const std::filesystem::path& path, std::size_t limit) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("cannot open resource in explicit mount");
    std::string bytes;
    char buffer[4096];
    while (file.read(buffer, sizeof(buffer)) || file.gcount()) {
        const auto size = static_cast<std::size_t>(file.gcount());
        if (size > limit - bytes.size()) throw std::length_error("resource exceeds per-file limit");
        bytes.append(buffer, size);
    }
    if (file.bad()) throw std::runtime_error("resource snapshot read failed");
    return bytes;
}
}
ResourceStream::ResourceStream(std::uint64_t size, ResourceStreamLimits limits)
    : size_(size), max_read_bytes_(limits.max_read_bytes) {
    detail::validate_stream_limits(limits);
    if (size > limits.max_file_bytes) throw std::length_error("resource stream file byte limit exceeded");
}
std::size_t ResourceStream::read_at(std::uint64_t offset, void* destination, std::size_t count) const {
    if (offset > size_) throw std::out_of_range("resource stream read starts outside extent");
    if (count > max_read_bytes_) throw std::length_error("resource stream read byte limit exceeded");
    if (count && !destination) throw std::invalid_argument("resource stream destination is null");
    const auto amount = static_cast<std::size_t>(std::min<std::uint64_t>(count, size_ - offset));
    if (amount) read_chunk(offset, static_cast<char*>(destination), amount);
    return amount;
}
std::unique_ptr<ResourceStream> Resources::open(std::string_view path, ResourceStreamLimits limits) const {
    detail::validate_stream_limits(limits);
    auto bytes = read(resource_key(path));
    if (!bytes) return {};
    if (bytes->size() > limits.max_buffer_bytes)
        throw std::length_error("custom resource stream buffer byte limit exceeded");
    const auto amount = bytes->size();
    return std::make_unique<detail::MemoryResourceStream>(
        std::make_shared<const std::string>(std::move(*bytes)), 0, amount, limits);
}
std::optional<ImmutableResourceIdentity> Resources::immutable_identity(std::string_view path) const {
    (void)resource_key(path);
    return std::nullopt;
}
std::unique_ptr<ResourceStream> Resources::open_pack_member(std::string_view) const { return {}; }
std::unique_ptr<ResourceFileSource> Resources::open_file_source(std::string_view path,
                                                             ResourceStreamLimits limits) const {
    const auto key = resource_key(path);
    auto opened = open(key, limits);
    if (!opened) return {};
    auto stream = std::shared_ptr<const ResourceStream>(std::move(opened));
    auto source = std::make_unique<ResourceFileSource>();
    source->backing_bytes = source->member_bytes = stream->size();
    source->max_read_bytes = stream->max_read_bytes();
    source->selected_path = key;
    source->read_at = [stream = std::move(stream)](std::uint64_t offset, void* target, std::size_t count) {
        return stream->read_at(offset, target, count);
    };
    return source;
}
std::optional<std::int64_t> Resources::modified_time_unix_seconds(std::string_view path) const {
    const auto key = resource_key(path);
    if (!contains(key)) return std::nullopt;
    throw std::logic_error("this present resource has no file timestamp provider");
}
std::string resource_key(std::string_view path) {
    if (path.empty() || path.size() > 1024)
        throw std::invalid_argument("resource path must be from 1 to 1024 bytes");
    std::string key;
    key.reserve(path.size());
    for (const unsigned char ch : path) {
        if (ch < 32 || ch == 127 || ch == ':')
            throw std::invalid_argument("resource path contains a control byte or unsupported alias/drive");
        key.push_back(ch == '\\' ? '/' : static_cast<char>(ch));
    }
    std::size_t begin = 0;
    while (begin < key.size()) {
        const auto end = key.find('/', begin);
        const auto length = (end == std::string::npos ? key.size() : end) - begin;
        const auto part = std::string_view(key).substr(begin, length);
        if (part.empty() || part == "." || part == "..")
            throw std::invalid_argument("resource path must be relative with no empty/dot components");
        if (end == std::string::npos) break;
        begin = end + 1;
        if (begin == key.size()) throw std::invalid_argument("resource path ends in a separator");
    }
    return key;
}
MemoryResources::MemoryResources(std::map<std::string, std::string> files, ResourceLimits limits) {
    detail::validate_limits(limits);
    if (files.size() > limits.max_files) throw std::length_error("resource count limit exceeded");
    for (auto& entry : files) {
        auto key = resource_key(entry.first);
        if (entry.second.size() > limits.max_file_bytes)
            throw std::length_error("resource exceeds per-file limit");
        if (entry.second.size() > limits.max_total_bytes - byte_count_)
            throw std::length_error("resource total byte limit exceeded");
        const auto amount = entry.second.size();
        const auto inserted = files_.emplace(std::move(key), std::make_shared<const std::string>(std::move(entry.second)));
        if (!inserted.second) throw std::invalid_argument("duplicate normalized resource path");
        byte_count_ += amount;
    }
}
std::optional<std::string> MemoryResources::read(std::string_view path) const {
    const auto found = files_.find(resource_key(path));
    if (found == files_.end()) return std::nullopt;
    return *found->second;
}
bool MemoryResources::any_indexed_file(const NamePredicate& matches) const {
    for (const auto& item : files_) if (matches(item.first)) return true;
    return false;
}
bool MemoryResources::contains(std::string_view path) const {
    return files_.find(resource_key(path)) != files_.end();
}
std::optional<ImmutableResourceIdentity> MemoryResources::immutable_identity(std::string_view path) const {
    auto key = resource_key(path);
    const auto found = files_.find(key);
    if (found == files_.end()) return std::nullopt;
    return ImmutableResourceIdentity{found->second, std::move(key)};
}
std::unique_ptr<ResourceStream> MemoryResources::open(std::string_view path, ResourceStreamLimits limits) const {
    detail::validate_stream_limits(limits);
    const auto found = files_.find(resource_key(path));
    if (found == files_.end()) return {};
    return std::make_unique<detail::MemoryResourceStream>(found->second, 0, found->second->size(), limits);
}
ResourceChain::ResourceChain(std::vector<std::shared_ptr<const Resources>> mounts)
    : mounts_(std::move(mounts)) {
    if (mounts_.size() > 32) throw std::length_error("resource mount count exceeds 32");
    for (const auto& mount : mounts_)
        if (!mount) throw std::invalid_argument("resource mount is null");
}
std::optional<std::string> ResourceChain::read(std::string_view path) const {
    const auto key = resource_key(path);
    for (const auto& mount : mounts_) {
        auto bytes = mount->read(key);
        if (bytes) return bytes;
    }
    return std::nullopt;
}
bool ResourceChain::any_indexed_file(const NamePredicate& matches) const {
    for (const auto& mount : mounts_) if (mount->any_indexed_file(matches)) return true;
    return false;
}
bool ResourceChain::contains(std::string_view path) const {
    const auto key = resource_key(path);
    for (const auto& mount : mounts_) if (mount->contains(key)) return true;
    return false;
}
std::optional<ImmutableResourceIdentity> ResourceChain::immutable_identity(std::string_view path) const {
    const auto key = resource_key(path);
    // A mutable higher mount must block lower immutable identities, including
    // when a new override becomes present between ordinary print operations.
    for (const auto& mount : mounts_)
        if (mount->contains(key)) return mount->immutable_identity(key);
    return std::nullopt;
}
std::unique_ptr<ResourceStream> ResourceChain::open(std::string_view path, ResourceStreamLimits limits) const {
    detail::validate_stream_limits(limits);
    const auto key = resource_key(path);
    for (const auto& mount : mounts_) {
        auto stream = mount->open(key, limits);
        if (stream) return stream;
    }
    return {};
}
std::unique_ptr<ResourceStream> ResourceChain::open_pack_member(std::string_view path) const {
    const auto key = resource_key(path);
    for (const auto& mount : mounts_)
        if (mount->contains(key)) return mount->open_pack_member(key);
    return {};
}
std::unique_ptr<ResourceFileSource> ResourceChain::open_file_source(std::string_view path,
                                                                 ResourceStreamLimits limits) const {
    detail::validate_stream_limits(limits);
    const auto key = resource_key(path);
    for (const auto& mount : mounts_) {
        auto source = mount->open_file_source(key, limits);
        if (source) return source;
    }
    return {};
}
std::optional<std::int64_t> ResourceChain::modified_time_unix_seconds(std::string_view path) const {
    const auto key = resource_key(path);
    for (const auto& mount : mounts_)
        if (mount->contains(key)) return mount->modified_time_unix_seconds(key);
    return std::nullopt;
}
std::shared_ptr<const MemoryResources> snapshot_directory(
    const std::filesystem::path& root, ResourceLimits limits) {
    detail::validate_limits(limits);
    const auto resolved = std::filesystem::canonical(root);
    if (!std::filesystem::is_directory(resolved))
        throw std::invalid_argument("explicit resource root is not a directory");
    std::map<std::string, std::string> files;
    std::size_t total = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(resolved)) {
        const auto status = entry.symlink_status();
        if (std::filesystem::is_symlink(status))
            throw std::invalid_argument("symlinks are unsupported in resource snapshots");
        if (std::filesystem::is_directory(status)) continue;
        if (!std::filesystem::is_regular_file(status))
            throw std::invalid_argument("non-regular resource is unsupported");
        if (files.size() >= limits.max_files) throw std::length_error("resource count limit exceeded");
        const auto key = resource_key(entry.path().lexically_relative(resolved).generic_u8string());
        if (entry.file_size() > limits.max_file_bytes)
            throw std::length_error("resource exceeds per-file limit");
        auto bytes = detail::read_snapshot_file(entry.path(), limits.max_file_bytes);
        if (bytes.size() > limits.max_total_bytes - total)
            throw std::length_error("resource total byte limit exceeded");
        total += bytes.size();
        if (!files.emplace(key, std::move(bytes)).second)
            throw std::invalid_argument("duplicate normalized resource path");
    }
    return std::make_shared<MemoryResources>(std::move(files), limits);
}
}
