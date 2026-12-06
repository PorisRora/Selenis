// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/resources.hpp"
#include <array>
#include <cstdint>

namespace selenis {
enum class PackFormat { pf6, pf8 };
// A pack member's physical extent, independent of an open stream's cursor.
// tell accepts a backing-file position and returns -1 outside the closed
// member range, including a failed/negative backing Tell. No IO is performed.
struct PackMemberExtent {
    std::uint64_t archive_offset = 0;
    std::uint64_t size = 0;
    std::int64_t tell(std::int64_t backing_position) const noexcept;
};
struct PackLimits {
    ResourceLimits resources;
    std::size_t max_archive_bytes = 96 * 1024 * 1024;
    std::size_t max_index_bytes = 4 * 1024 * 1024;
};
// Limited ASCII PF6/PF8 serializer subset, not full official pack parity.
// Serialized storage Strings are consumed; members always use this archive.
class PackResources final : public Resources {
public:
    bool any_indexed_file(const NamePredicate&) const override;
    explicit PackResources(std::string archive, PackLimits limits = {});
    std::optional<std::string> read(std::string_view path) const override;
    bool contains(std::string_view path) const override;
    std::optional<ImmutableResourceIdentity> immutable_identity(std::string_view path) const override;
    std::optional<PackMemberExtent> member_extent(std::string_view path) const;
    std::unique_ptr<ResourceStream> open(std::string_view path,
                                        ResourceStreamLimits limits = {}) const override;
    std::unique_ptr<ResourceFileSource> open_file_source(std::string_view path,
        ResourceStreamLimits limits = {}) const override;
    bool get_file_list(std::vector<std::string>& output, ResourceLimits limits = {}) const;
    PackFormat format() const noexcept { return format_; }
    std::size_t file_count() const noexcept { return files_.size(); }
    std::size_t byte_count() const noexcept { return byte_count_; }
    std::size_t archive_bytes() const noexcept { return archive_->size(); }
private:
    struct Record { std::size_t offset, amount; };
    std::shared_ptr<const std::string> archive_;
    std::map<std::string, Record> files_;
    std::array<unsigned char, 20> mask_{};
    PackFormat format_ = PackFormat::pf6;
    std::size_t byte_count_ = 0;
};
// Read-only immutable snapshot; does not extract files or mount a game automatically.
std::shared_ptr<const PackResources> snapshot_pack(
    const std::filesystem::path& path, PackLimits limits = {});

struct FilePackLimits {
    std::uint64_t max_archive_bytes = UINT64_C(4) * 1024 * 1024 * 1024;
    std::size_t max_index_bytes = 16 * 1024 * 1024;
    std::size_t max_files = 131072;
    std::size_t max_read_bytes = maximum_script_bytes;
};
struct FilePackStats {
    std::uint64_t payload_read_calls = 0;
    std::uint64_t payload_bytes_read = 0;
};
// Fixed read-only file handle and owned index; payload is read on demand.
// Member keys retain valid UTF-8 bytes; slash normalization and ASCII case checks only.
// The backing file must remain unchanged for the lifetime of this provider.
class FilePackResources final : public Resources {
public:
    bool any_indexed_file(const NamePredicate&) const override;
    explicit FilePackResources(const std::filesystem::path& path, FilePackLimits limits = {});
#ifdef __ANDROID__
    // Retains a private handle and uses positional reads. The caller keeps its fd and cursor.
    FilePackResources(int document_fd, std::string display_name, FilePackLimits limits = {});
#endif
    ~FilePackResources();
    FilePackResources(const FilePackResources&) = delete;
    FilePackResources& operator=(const FilePackResources&) = delete;
    std::optional<std::string> read(std::string_view path) const override;
    std::optional<std::string> read_range(std::string_view path, std::uint64_t offset,
                                         std::size_t count) const;
    bool contains(std::string_view path) const override;
    std::optional<ImmutableResourceIdentity> immutable_identity(std::string_view path) const override;
    std::optional<PackMemberExtent> member_extent(std::string_view path) const;
    std::unique_ptr<ResourceStream> open(std::string_view path,
                                        ResourceStreamLimits limits = {}) const override;
    std::unique_ptr<ResourceStream> open_pack_member(std::string_view path) const override;
    std::unique_ptr<ResourceFileSource> open_file_source(std::string_view path,
        ResourceStreamLimits limits = {}) const override;
    bool get_file_list(std::vector<std::string>& output, ResourceLimits limits = {}) const;
    PackFormat format() const noexcept;
    std::size_t file_count() const noexcept;
    std::uint64_t byte_count() const noexcept;
    std::uint64_t archive_bytes() const noexcept;
    std::size_t index_bytes() const noexcept;
    FilePackStats stats() const;
private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};
std::shared_ptr<const FilePackResources> open_pack(
    const std::filesystem::path& path, FilePackLimits limits = {});
// Actual selected archive/index -> caller names. Only an explicit absolute
// file path is admitted. Missing returns false and preserves caller output;
// malformed/provider/budget failures throw before any output publication.
bool pack_file_list(const std::filesystem::path& archive, std::vector<std::string>& output,
                    FilePackLimits source_limits = {}, ResourceLimits output_limits = {});
}
