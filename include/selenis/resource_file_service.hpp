// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/commands.hpp"
#include "selenis/encoding.hpp"
#include "selenis/isolated_file_store.hpp"
#include <functional>

namespace selenis {
struct ResourceFileCacheLimits {
    std::size_t max_files = 16;
    std::uint64_t max_extent_bytes = UINT64_C(64) * 1024 * 1024;
};
struct ResourceFileCacheStats {
    std::size_t files = 0;
    std::uint64_t extent_bytes = 0;
};
// The Runtime's resource facade: an explicit readonly source and optional
// embedding-owned store. Whole reads/contains keep the source's existing
// policies. Only readonly open lookups are cached, with exact request limits.
// Clearing/replacing cached records never retires a returned stream.
// Access is serial on the construction thread, as required by providers/store.
class ResourceFileService final : public Resources {
public:
    explicit ResourceFileService(std::shared_ptr<const Resources> readonly,
        std::shared_ptr<IsolatedFileStore> writable = {}, ResourceFileCacheLimits limits = {});
    ~ResourceFileService();
    ResourceFileService(const ResourceFileService&) = delete;
    ResourceFileService& operator=(const ResourceFileService&) = delete;
    std::optional<std::string> read(std::string_view path) const override;
    bool contains(std::string_view path) const override;
    std::optional<ImmutableResourceIdentity> immutable_identity(std::string_view path) const override;
    std::unique_ptr<ResourceStream> open(std::string_view path,
        ResourceStreamLimits limits = {}) const override;
    std::unique_ptr<ResourceStream> open_pack_member(std::string_view path) const override;
    std::unique_ptr<ResourceFileSource> open_file_source(std::string_view path,
        ResourceStreamLimits limits = {}) const override;
    std::optional<std::int64_t> modified_time_unix_seconds(std::string_view path) const override;
    // Explicit companion lookup: preserve the path, remove only its final
    // basename extension and append the caller's owned suffix. The ordinary
    // provider/cache/overlay rules still apply; this does not decode alpha.
    std::unique_ptr<ResourceStream> open_sibling(std::string_view path, std::string_view suffix,
        ResourceStreamLimits limits = {}, EngineCharset charset = EngineCharset::utf8) const;
    // The file_update_time consumer selects the embedding's save root alone.
    // Missing stays missing; assets and the readonly facade never substitute.
    std::optional<std::int64_t> save_modified_time_unix_seconds(std::string_view path) const;
    // Missing source returns nullopt without touching destination. All source
    // bytes are read before store publication; empty resources copy normally.
    // Targets are literal portable store keys; no OS or writable-alias fallback.
    std::optional<std::size_t> copy(std::string_view source, std::string_view destination);
    bool remove(std::string_view target);
    void clear_cache();
    ResourceFileCacheStats cache_stats() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
enum class FileCommandOperation { copy, remove, clear_cache };
struct FileCommandResult {
    FileCommandOperation operation;
    bool completed = false;
    std::size_t copied_bytes = 0;
};
using FileResourcePathResolver = std::function<std::optional<std::string>(std::string_view)>;
// Consume the already-expanded/filtered ordinary file tag. Resolve source
// aliases through the Runtime's existing MagicPaths; targets stay store keys.
// Missing files are explicit results. Unsupported selectors/fields throw.
FileCommandResult consume_file_command(const ScriptTag& tag, ResourceFileService& files,
    const FileResourcePathResolver& resolve_source = {});
}
