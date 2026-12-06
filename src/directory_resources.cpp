// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/directory_resources.hpp"
#include "selenis/resource_file.hpp"
#include "file_metadata.hpp"
#include "resource_stream.hpp"
#include <fstream>
#include <limits>
#include <mutex>
#include <stdexcept>

namespace selenis {
namespace {
void validate_directory_limits(const DirectoryResourceLimits& limits) {
    if (!limits.max_file_bytes || !limits.max_files || !limits.max_index_bytes
        || !limits.max_read_bytes || !limits.max_open_streams)
        throw std::invalid_argument("directory resource limits must be positive");
}
void require_regular_file(const std::filesystem::path& path) {
    const auto status = std::filesystem::symlink_status(path);
    if (std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status))
        throw std::invalid_argument("indexed directory resource is not a regular non-symlink file");
}
struct StreamSlots {
    explicit StreamSlots(std::size_t maximum) : maximum(maximum) {}
    const std::size_t maximum;
    std::size_t active = 0;
    mutable std::mutex mutex;
};
class StreamLease {
public:
    explicit StreamLease(std::shared_ptr<StreamSlots> slots) : slots_(std::move(slots)) {
        std::lock_guard<std::mutex> lock(slots_->mutex);
        if (slots_->active == slots_->maximum)
            throw std::length_error("directory resource open-stream limit exceeded");
        ++slots_->active;
    }
    ~StreamLease() {
        std::lock_guard<std::mutex> lock(slots_->mutex);
        --slots_->active;
    }
    StreamLease(const StreamLease&) = delete;
    StreamLease& operator=(const StreamLease&) = delete;
private:
    std::shared_ptr<StreamSlots> slots_;
};
class DirectoryFileStream final : public ResourceStream {
public:
    DirectoryFileStream(const std::filesystem::path& path, std::uint64_t amount,
                        ResourceStreamLimits limits, std::shared_ptr<StreamSlots> slots)
        : ResourceStream(amount, limits), lease_(std::move(slots)), file_(path, std::ios::binary) {
        if (!file_) throw std::runtime_error("cannot open indexed directory resource");
        file_.seekg(0, std::ios::end);
        const auto end = file_.tellg();
        if (end < 0 || static_cast<std::uint64_t>(end) != amount)
            throw std::runtime_error("indexed directory resource size changed");
    }
private:
    void read_chunk(std::uint64_t offset, char* destination, std::size_t count) const override {
        if (offset > static_cast<std::uint64_t>(std::numeric_limits<std::streamoff>::max())
            || count > static_cast<std::uint64_t>(std::numeric_limits<std::streamsize>::max()))
            throw std::length_error("directory resource read exceeds stream range");
        std::lock_guard<std::mutex> lock(mutex_);
        file_.clear();
        file_.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
        if (!file_) throw std::runtime_error("directory resource stream seek failed");
        file_.read(destination, static_cast<std::streamsize>(count));
        if (file_.gcount() != static_cast<std::streamsize>(count) || file_.bad())
            throw std::runtime_error("directory resource stream read was truncated");
    }
    // file_ is destroyed before lease_, releasing the slot after the handle.
    StreamLease lease_;
    mutable std::mutex mutex_;
    mutable std::ifstream file_;
};
}
struct ReadOnlyDirectoryResources::Impl {
    struct Record { std::filesystem::path relative; std::uint64_t amount; };
    Impl(const std::filesystem::path& selected_root, std::string_view prefix,
         DirectoryResourceLimits selected_limits)
        : limits(selected_limits), slots(std::make_shared<StreamSlots>(limits.max_open_streams)) {
        validate_directory_limits(limits);
        const auto status = std::filesystem::symlink_status(selected_root);
        if (std::filesystem::is_symlink(status) || !std::filesystem::is_directory(status))
            throw std::invalid_argument("explicit media root must be a non-symlink directory");
        root = std::filesystem::canonical(selected_root);
        const auto virtual_prefix = resource_key(prefix);
        for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
            const auto entry_status = entry.symlink_status();
            if (std::filesystem::is_symlink(entry_status))
                throw std::invalid_argument("symlinks are unsupported in directory resources");
            if (std::filesystem::is_directory(entry_status)) continue;
            require_regular_file(entry.path());
            if (files.size() >= limits.max_files)
                throw std::length_error("directory resource file-count limit exceeded");
            const auto relative = entry.path().lexically_relative(root);
            const auto relative_key = resource_key(relative.generic_u8string());
            const auto key = resource_key(virtual_prefix + "/" + relative_key);
            const auto amount = entry.file_size();
            if (amount > limits.max_file_bytes)
                throw std::length_error("directory resource file-byte limit exceeded");
            if (amount > std::numeric_limits<std::uint64_t>::max() - bytes)
                throw std::length_error("directory resource total-byte accounting overflow");
            const auto metadata = sizeof(Record) + key.size() + relative.native().size() * sizeof(std::filesystem::path::value_type);
            if (metadata > limits.max_index_bytes - index_size)
                throw std::length_error("directory resource index-byte limit exceeded");
            if (!files.emplace(key, Record{relative, amount}).second)
                throw std::invalid_argument("duplicate normalized directory resource path");
            bytes += amount;
            index_size += metadata;
        }
    }
    std::filesystem::path checked_path(const Record& record) const {
        if (std::filesystem::is_symlink(std::filesystem::symlink_status(root))
            || std::filesystem::canonical(root) != root)
            throw std::invalid_argument("explicit media root changed to a linked path");
        auto path = root;
        for (const auto& part : record.relative) {
            path /= part;
            if (std::filesystem::is_symlink(std::filesystem::symlink_status(path)))
                throw std::invalid_argument("indexed directory resource changed to a symlink");
        }
        require_regular_file(path);
        return path;
    }
    DirectoryResourceLimits limits;
    std::filesystem::path root;
    std::map<std::string, Record> files;
    std::uint64_t bytes = 0;
    std::size_t index_size = 0;
    std::shared_ptr<StreamSlots> slots;
};
ReadOnlyDirectoryResources::ReadOnlyDirectoryResources(const std::filesystem::path& root,
                                                       std::string_view virtual_prefix,
                                                       DirectoryResourceLimits limits)
    : impl_(std::make_shared<Impl>(root, virtual_prefix, limits)) {}
ReadOnlyDirectoryResources::~ReadOnlyDirectoryResources() = default;
std::optional<std::string> ReadOnlyDirectoryResources::read(std::string_view path) const {
    ResourceStreamLimits limits;
    limits.max_file_bytes = impl_->limits.max_file_bytes;
    limits.max_read_bytes = impl_->limits.max_read_bytes;
    auto stream = open(path, limits);
    if (!stream) return std::nullopt;
    if (stream->size() > limits.max_read_bytes)
        throw std::length_error("directory resource whole-read byte limit exceeded");
    std::string bytes(static_cast<std::size_t>(stream->size()), '\0');
    stream->read_at(0, bytes.data(), bytes.size());
    return bytes;
}
bool ReadOnlyDirectoryResources::any_indexed_file(const NamePredicate& matches) const {
    for (const auto& item : impl_->files) if (matches(item.first)) return true;
    return false;
}
bool ReadOnlyDirectoryResources::contains(std::string_view path) const {
    return impl_->files.find(resource_key(path)) != impl_->files.end();
}
std::unique_ptr<ResourceStream> ReadOnlyDirectoryResources::open(std::string_view path,
                                                               ResourceStreamLimits limits) const {
    detail::validate_stream_limits(limits);
    const auto found = impl_->files.find(resource_key(path));
    if (found == impl_->files.end()) return {};
    if (limits.max_read_bytes > impl_->limits.max_read_bytes)
        limits.max_read_bytes = impl_->limits.max_read_bytes;
    return std::make_unique<DirectoryFileStream>(impl_->checked_path(found->second),
                                               found->second.amount, limits, impl_->slots);
}
std::size_t ReadOnlyDirectoryResources::file_count() const noexcept { return impl_->files.size(); }
std::unique_ptr<ResourceFileSource> ReadOnlyDirectoryResources::open_file_source(std::string_view path,
                                                                              ResourceStreamLimits limits) const {
    detail::validate_stream_limits(limits);
    const auto found = impl_->files.find(resource_key(path));
    if (found == impl_->files.end()) return {};
    const auto physical = impl_->checked_path(found->second);
    limits.max_read_bytes = std::min(limits.max_read_bytes, impl_->limits.max_read_bytes);
    auto stream = std::make_shared<DirectoryFileStream>(physical, found->second.amount, limits, impl_->slots);
    auto source = std::make_unique<ResourceFileSource>();
    source->backing_bytes = source->member_bytes = stream->size();
    source->max_read_bytes = stream->max_read_bytes();
    source->selected_path = physical.generic_u8string();
    source->read_at = [stream = std::move(stream)](std::uint64_t offset, void* target, std::size_t count) {
        return stream->read_at(offset, target, count);
    };
    return source;
}
std::optional<std::int64_t> ReadOnlyDirectoryResources::modified_time_unix_seconds(std::string_view path) const {
    const auto found = impl_->files.find(resource_key(path));
    if (found == impl_->files.end()) return std::nullopt;
    return detail::file_modification_time(impl_->checked_path(found->second));
}
std::uint64_t ReadOnlyDirectoryResources::byte_count() const noexcept { return impl_->bytes; }
std::size_t ReadOnlyDirectoryResources::index_bytes() const noexcept { return impl_->index_size; }
std::size_t ReadOnlyDirectoryResources::active_streams() const {
    std::lock_guard<std::mutex> lock(impl_->slots->mutex);
    return impl_->slots->active;
}
}
