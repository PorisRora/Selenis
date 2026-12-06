// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/resources.hpp"

namespace selenis {
struct DirectoryResourceLimits {
    std::uint64_t max_file_bytes = UINT64_C(4) * 1024 * 1024 * 1024;
    std::size_t max_files = 131072;
    std::size_t max_index_bytes = 16 * 1024 * 1024;
    std::size_t max_read_bytes = maximum_script_bytes;
    std::size_t max_open_streams = 32;
};
// An explicit, indexed read-only subtree, e.g. root=/game/movie, prefix="movie".
// Construction reads metadata only. The selected tree must remain unchanged;
// symlinks/nonregular files are rejected, and new files are never discovered.
// This is an embedding policy, not a filesystem sandbox against concurrent edits.
class ReadOnlyDirectoryResources final : public Resources {
public:
    bool any_indexed_file(const NamePredicate&) const override;
    ReadOnlyDirectoryResources(const std::filesystem::path& root, std::string_view virtual_prefix,
                              DirectoryResourceLimits limits = {});
    ~ReadOnlyDirectoryResources();
    ReadOnlyDirectoryResources(const ReadOnlyDirectoryResources&) = delete;
    ReadOnlyDirectoryResources& operator=(const ReadOnlyDirectoryResources&) = delete;
    std::optional<std::string> read(std::string_view path) const override;
    bool contains(std::string_view path) const override;
    std::unique_ptr<ResourceStream> open(std::string_view path,
                                        ResourceStreamLimits limits = {}) const override;
    std::unique_ptr<ResourceFileSource> open_file_source(std::string_view path,
        ResourceStreamLimits limits = {}) const override;
    std::optional<std::int64_t> modified_time_unix_seconds(std::string_view path) const override;
    std::size_t file_count() const noexcept;
    std::uint64_t byte_count() const noexcept;
    std::size_t index_bytes() const noexcept;
    std::size_t active_streams() const;
private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};
}
