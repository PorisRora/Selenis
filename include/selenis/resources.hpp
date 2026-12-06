// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "capacity_defaults.hpp"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {
struct ResourceFileSource;
inline constexpr std::size_t maximum_script_bytes = capacity::script_bytes;
struct ResourceLimits {
    std::size_t max_file_bytes = maximum_script_bytes;
    std::size_t max_total_bytes = 64 * 1024 * 1024;
    std::size_t max_files = capacity::resource_files;
};
struct ResourceStreamLimits {
    std::uint64_t max_file_bytes = UINT64_C(4) * 1024 * 1024 * 1024;
    std::size_t max_read_bytes = 64 * 1024;
    // Only the fallback for custom read-only providers materializes a file.
    std::size_t max_buffer_bytes = maximum_script_bytes;
};
// Owned, read-only extent. Positional reads do not maintain a shared cursor.
// A stream remains usable after its Resources mount has been destroyed.
class ResourceStream {
public:
    virtual ~ResourceStream() = default;
    std::uint64_t size() const noexcept { return size_; }
    std::size_t max_read_bytes() const noexcept { return max_read_bytes_; }
    // A request crossing EOF returns the remaining bytes; at EOF it returns 0.
    // Out-of-range offsets, oversized requests, and actual IO failures throw.
    std::size_t read_at(std::uint64_t offset, void* destination, std::size_t count) const;
protected:
    ResourceStream(std::uint64_t size, ResourceStreamLimits limits);
private:
    virtual void read_chunk(std::uint64_t offset, char* destination, std::size_t count) const = 0;
    std::uint64_t size_;
    std::size_t max_read_bytes_;
};
// Project mount policy, not a reconstruction of official path normalization.
std::string resource_key(std::string_view path);
// Explicit provider guarantee: this exact key keeps the same present bytes
// while its identity owner lives. Unknown/mutable/missing resources return no
// identity; a pathname or timestamp alone never establishes this guarantee.
struct ImmutableResourceIdentity {
    std::shared_ptr<const void> owner;
    std::string key;
};
class Resources {
public:
    using NamePredicate = std::function<bool(std::string_view)>;
    // Only indexed names are visited; opening the name on the outer Resources
    // resolves the winning mount. Custom providers may have no enumerable index.
    virtual bool any_indexed_file(const NamePredicate&) const { return false; }
    virtual ~Resources() = default;
    virtual std::optional<std::string> read(std::string_view path) const = 0;
    virtual bool contains(std::string_view path) const = 0;
    virtual std::optional<ImmutableResourceIdentity> immutable_identity(std::string_view path) const;
    // Missing returns null. Errors never fall through to another mount.
    // The default adapter is for bounded custom providers, not large media.
    virtual std::unique_ptr<ResourceStream> open(std::string_view path,
                                                ResourceStreamLimits limits = {}) const;
    // Resolve the winning file-pack member on the provider owner. A returned
    // extent pins its archive, allocates no payload, and supports worker reads.
    // No extent means the caller must use its normal resource lookup.
    virtual std::unique_ptr<ResourceStream> open_pack_member(std::string_view path) const;
    // An owned source for the engine's live cursor receiver. Paths have
    // already been converted/normalized at that receiver's boundary.
    virtual std::unique_ptr<ResourceFileSource> open_file_source(std::string_view path,
        ResourceStreamLimits limits = {}) const;
    // Missing returns nullopt. A present source without timestamp metadata
    // explicitly refuses the query; it cannot borrow a lower mount's time.
    virtual std::optional<std::int64_t> modified_time_unix_seconds(std::string_view path) const;
};
class MemoryResources final : public Resources {
public:
    bool any_indexed_file(const NamePredicate&) const override;
    explicit MemoryResources(std::map<std::string, std::string> files = {}, ResourceLimits limits = {});
    std::optional<std::string> read(std::string_view path) const override;
    bool contains(std::string_view path) const override;
    std::optional<ImmutableResourceIdentity> immutable_identity(std::string_view path) const override;
    std::unique_ptr<ResourceStream> open(std::string_view path,
                                        ResourceStreamLimits limits = {}) const override;
    std::size_t file_count() const noexcept { return files_.size(); }
    std::size_t byte_count() const noexcept { return byte_count_; }
private:
    std::map<std::string, std::shared_ptr<const std::string>> files_;
    std::size_t byte_count_ = 0;
};
class ResourceChain final : public Resources {
public:
    bool any_indexed_file(const NamePredicate&) const override;
    // First mount wins, including empty resources; errors never fall through.
    explicit ResourceChain(std::vector<std::shared_ptr<const Resources>> mounts);
    std::optional<std::string> read(std::string_view path) const override;
    bool contains(std::string_view path) const override;
    std::optional<ImmutableResourceIdentity> immutable_identity(std::string_view path) const override;
    std::unique_ptr<ResourceStream> open(std::string_view path,
                                        ResourceStreamLimits limits = {}) const override;
    std::unique_ptr<ResourceStream> open_pack_member(std::string_view path) const override;
    std::unique_ptr<ResourceFileSource> open_file_source(std::string_view path,
        ResourceStreamLimits limits = {}) const override;
    std::optional<std::int64_t> modified_time_unix_seconds(std::string_view path) const override;
private:
    std::vector<std::shared_ptr<const Resources>> mounts_;
};
// Explicit read-only snapshot. No symlinks, writes, cwd/save fallback or live watching.
std::shared_ptr<const MemoryResources> snapshot_directory(
    const std::filesystem::path& root, ResourceLimits limits = {});
}
