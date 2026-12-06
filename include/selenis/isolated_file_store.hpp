// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/resources.hpp"
#include <cstdint>
#include <functional>
#include <limits>
#include <vector>

namespace selenis {
// Explicit embedding-owned scratch namespace, independent of resource/save roots.
class IsolatedFileStore final : public Resources {
    struct Impl;
public:
    using Resources::open; // Keep the explicit read-only stream overload visible.
    enum class Mode { read, write, append, read_update, write_update, append_update };
    enum class Origin { set, current, end };
    class File {
    public:
        ~File(); // Releases a handle; does not report an implicit flush as successful.
        File(const File&) = delete;
        File& operator=(const File&) = delete;
        bool readable() const;
        bool writable() const;
        std::string_view bytes() const;
        std::size_t position() const;
        std::size_t seek(Origin origin, std::int64_t offset);
        void write(std::string_view bytes,
                   std::size_t total_limit = std::numeric_limits<std::size_t>::max());
        // Named directory entries atomically publish complete native bytes.
        // An unlinked File completes only its shared buffered identity: it has
        // no persistence path and never recreates a removed/reused pathname.
        void flush();
        void close(); // A flush failure leaves this handle open and retryable.
    private:
        friend class IsolatedFileStore;
        struct State;
        explicit File(std::unique_ptr<State> state);
        std::unique_ptr<State> state_;
    };

    // The default backend owns bytes in memory; construction performs no OS IO.
    explicit IsolatedFileStore(ResourceLimits limits = {});
    // Creates exactly one new directory beneath an existing, non-linked parent.
    // Existing roots (even empty ones) are rejected; no existing files are imported.
    static std::shared_ptr<IsolatedFileStore> create_directory(
        const std::filesystem::path& new_root, ResourceLimits limits = {});
    // Explicitly reopen a v1 owned directory created by this module. A strict
    // owner manifest, its complete namespace and current budgets must match.
    // Unmarked roots are rejected; no migration or resource/save fallback.
    static std::shared_ptr<IsolatedFileStore> reopen_existing(
        const std::filesystem::path& owned_root, ResourceLimits limits = {});
    // For a host-selected save directory shared with another game engine.
    // At open, take up native slots/globals, their thumbnails and bounded standalone
    // Lua save tables in the same profile.
    // Unrelated game files remain outside the writable namespace.
    static std::shared_ptr<IsolatedFileStore> open_native_saves(
        const std::filesystem::path& root, std::string save_directory, ResourceLimits limits = {});
    ~IsolatedFileStore();
    IsolatedFileStore(const IsolatedFileStore&) = delete;
    IsolatedFileStore& operator=(const IsolatedFileStore&) = delete;

    static std::string key(std::string_view path); // Portable writable keys, stricter than resource_key.
    // initial seeds a missing update/append file from explicit readonly resources.
    // No provider is consulted here. Missing read/read_update returns nullptr.
    std::unique_ptr<File> open(std::string_view path, Mode mode,
        std::optional<std::string> initial = std::nullopt,
        std::size_t total_limit = std::numeric_limits<std::size_t>::max());
    // Read/contains use resource_key so a ResourceChain can fall through for names
    // which are valid in readonly packs but cannot be written as portable files.
    std::optional<std::string> read(std::string_view path) const override;
    // Direct readonly streams enforce the known owned Entry extent before copying.
    std::unique_ptr<ResourceStream> open(std::string_view path,
        ResourceStreamLimits limits = {}) const override;
    // Refuse the known owned Entry extent before allocating a return copy.
    // Missing remains nullopt; a zero bound admits only an existing empty file.
    std::optional<std::string> read_bounded(std::string_view path, std::size_t max_bytes) const;
    // Read only the requested prefix of an existing owned entry.
    std::optional<std::string> read_prefix(std::string_view path, std::size_t max_bytes) const;
    std::optional<std::size_t> file_size(std::string_view path) const;
    bool contains(std::string_view path) const override;
    // Last persisted native modification time, in Unix seconds. Missing names
    // and memory-only entries have no timestamp. Does not flush buffered writes.
    std::optional<std::int64_t> modified_time_unix_seconds(std::string_view path) const;
    bool remove(std::string_view path); // false for missing; operational failures throw.
    // Publish complete owned bytes without truncating an existing Entry first.
    // Open views keep their identity/cursors and observe the replacement. Source
    // reads and all budget/allocation checks must finish before this call.
    // Directory publication uses the existing staged replacement and manifest;
    // it is not a whole-store power-loss transaction. Operational failures throw.
    void replace(std::string_view path, std::string bytes,
        std::size_t total_limit = std::numeric_limits<std::size_t>::max());
    enum class SlotCommitPoint {
        before_data_write, during_data_write, after_data_write,
        before_journal_publish, after_journal_publish,
        before_data_publish, after_data_publish,
        before_manifest_publish, during_manifest_write, after_manifest_publish, before_journal_retire
    };
    struct Replacement {
        std::string path, bytes;
    };
    using ReplacementObserver = std::function<void(SlotCommitPoint, std::string_view)>;
    // Publish one generation of related files. A directory journal commits
    // only after the complete values are recorded. On an exception after
    // that decision, release the store and reopen to finish the publication.
    // The serial observer receives the file name for per-file boundaries.
    void replace_group(std::vector<Replacement> replacements, const ReplacementObserver& observer = {});
    // Memory replaces destination; directory replacement rejects before OS mutation.
    bool rename(std::string_view from, std::string_view to);
    std::size_t file_count() const;
    std::size_t open_file_count() const;
    std::size_t owned_bytes() const; // Includes unlinked entries retained by open files.
    const ResourceLimits& limits() const;
    bool directory_backed() const;
    struct FlushStats {
        std::uint64_t flush_calls = 0;
        std::uint64_t flush_us = 0;
    };
    FlushStats flush_stats() const noexcept;
    void reset_flush_stats() noexcept;
private:
    static std::shared_ptr<IsolatedFileStore> open_directory(
        const std::filesystem::path&, ResourceLimits, std::optional<std::string> native_saves);
    std::shared_ptr<Impl> impl_;
};
}
