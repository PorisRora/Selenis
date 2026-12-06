// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/command_policy.hpp"
#include "selenis/resource_file_service.hpp"
#include "selenis/resource_file.hpp"
#include "resource_stream.hpp"
#include <algorithm>
#include <stdexcept>
#include <thread>
#include <utility>

namespace selenis {
namespace {
bool same_limits(const ResourceStreamLimits& a, const ResourceStreamLimits& b) {
    return a.max_file_bytes == b.max_file_bytes && a.max_read_bytes == b.max_read_bytes
        && a.max_buffer_bytes == b.max_buffer_bytes;
}
class SharedResourceStream final : public ResourceStream {
public:
    SharedResourceStream(std::shared_ptr<const ResourceStream> source, ResourceStreamLimits limits)
        : ResourceStream(source->size(), limits), source_(std::move(source)) {}
private:
    void read_chunk(std::uint64_t offset, char* destination, std::size_t count) const override {
        if (source_->read_at(offset, destination, count) != count)
            throw std::runtime_error("cached resource stream returned a short read inside its extent");
    }
    std::shared_ptr<const ResourceStream> source_;
};
std::unique_ptr<ResourceStream> share_stream(
        const std::shared_ptr<const ResourceStream>& source, ResourceStreamLimits limits) {
    limits.max_read_bytes = std::min(limits.max_read_bytes, source->max_read_bytes());
    return std::make_unique<SharedResourceStream>(source, limits);
}
std::string_view c_prefix(std::string_view value) {
    return value.substr(0, value.find('\0'));
}
const std::string& required(const ScriptTag& tag, const char* name) {
    const auto found = tag.parameters.find(name);
    if (found == tag.parameters.end())
        throw std::invalid_argument(std::string("file requires ") + name);
    return found->second;
}
void allowed(const ScriptTag& tag, FileCommandOperation operation) {
    for (const auto& field : tag.parameters) {
        if (field.first == "command" || event_routing_field(tag, field.first)) continue;
        if (operation == FileCommandOperation::copy && (field.first == "src" || field.first == "dst")) continue;
        if (operation == FileCommandOperation::remove && field.first == "target") continue;
        { if (!command_log_and_return) throw std::invalid_argument("unsupported file parameter: " + field.first); }
    }
}
}
struct ResourceFileService::Impl {
    struct Cached {
        std::shared_ptr<const ResourceStream> stream;
        ResourceStreamLimits request;
    };
    std::shared_ptr<const Resources> readonly;
    std::shared_ptr<IsolatedFileStore> writable;
    ResourceFileCacheLimits limits;
    const std::thread::id thread = std::this_thread::get_id();
    mutable std::map<std::string, Cached> cache;
    mutable std::uint64_t cached_bytes = 0;

    Impl(std::shared_ptr<const Resources> source, std::shared_ptr<IsolatedFileStore> store,
         ResourceFileCacheLimits selected)
        : readonly(std::move(source)), writable(std::move(store)), limits(selected) {
        if (!readonly) throw std::invalid_argument("resource file service requires an explicit readonly source");
        if (!limits.max_files || limits.max_files > 4096 || !limits.max_extent_bytes)
            throw std::invalid_argument("resource lookup cache limits are invalid");
    }
    void check_thread() const {
        if (thread != std::this_thread::get_id())
            throw std::logic_error("resource file service belongs to its construction thread");
    }
    void erase(std::map<std::string, Cached>::iterator entry) const {
        cached_bytes -= entry->second.stream->size();
        cache.erase(entry);
    }
};
ResourceFileService::ResourceFileService(std::shared_ptr<const Resources> readonly,
        std::shared_ptr<IsolatedFileStore> writable, ResourceFileCacheLimits limits)
    : impl_(std::make_unique<Impl>(std::move(readonly), std::move(writable), limits)) {}
ResourceFileService::~ResourceFileService() = default;
std::optional<std::string> ResourceFileService::read(std::string_view path) const {
    impl_->check_thread();
    const auto key = resource_key(path);
    if (impl_->writable) {
        auto bytes = impl_->writable->read(key);
        if (bytes) return bytes;
    }
    return impl_->readonly->read(key);
}
bool ResourceFileService::contains(std::string_view path) const {
    impl_->check_thread();
    const auto key = resource_key(path);
    return (impl_->writable && impl_->writable->contains(key)) || impl_->readonly->contains(key);
}
std::optional<ImmutableResourceIdentity> ResourceFileService::immutable_identity(std::string_view path) const {
    impl_->check_thread();
    const auto key = resource_key(path);
    if (impl_->writable && impl_->writable->contains(key)) return std::nullopt;
    return impl_->readonly->immutable_identity(key);
}
std::unique_ptr<ResourceStream> ResourceFileService::open_pack_member(std::string_view path) const {
    impl_->check_thread();
    const auto key = resource_key(path);
    if (impl_->writable && impl_->writable->contains(key)) return {};
    return impl_->readonly->open_pack_member(key);
}
std::unique_ptr<ResourceStream> ResourceFileService::open(std::string_view path, ResourceStreamLimits limits) const {
    impl_->check_thread();
    detail::validate_stream_limits(limits);
    const auto key = resource_key(path);
    if (impl_->writable) {
        // Admit the known Entry extent before making any owning copy.
        const auto bound = static_cast<std::size_t>(std::min<std::uint64_t>(
            limits.max_file_bytes, limits.max_buffer_bytes));
        auto bytes = impl_->writable->read_bounded(key, bound);
        if (bytes) {
            const auto amount = bytes->size();
            return std::make_unique<detail::MemoryResourceStream>(
                std::make_shared<const std::string>(std::move(*bytes)), 0, amount, limits);
        }
    }
    auto found = impl_->cache.find(key);
    if (found != impl_->cache.end() && same_limits(found->second.request, limits))
        return share_stream(found->second.stream, limits);
    // Release a cache-owned slot before opening another source. Active readers
    // retain their independent shared ownership; provider limits still apply.
    if (found != impl_->cache.end()) impl_->erase(found);
    else if (impl_->cache.size() == impl_->limits.max_files) impl_->erase(impl_->cache.begin());
    auto opened = impl_->readonly->open(key, limits);
    if (!opened) return {};
    if (opened->size() > impl_->limits.max_extent_bytes - impl_->cached_bytes)
        return opened; // Large streams work without becoming retained cache entries.
    auto shared = std::shared_ptr<const ResourceStream>(std::move(opened));
    auto result = share_stream(shared, limits);
    impl_->cache.emplace(key, Impl::Cached{shared, limits});
    impl_->cached_bytes += shared->size();
    return result;
}
std::optional<std::size_t> ResourceFileService::copy(std::string_view source, std::string_view destination) {
    impl_->check_thread();
    if (!impl_->writable) throw std::logic_error("file copy requires an explicit isolated store");
    const auto target = IsolatedFileStore::key(destination);
    ResourceStreamLimits limits;
    limits.max_file_bytes = impl_->writable->limits().max_file_bytes;
    limits.max_buffer_bytes = impl_->writable->limits().max_file_bytes;
    auto stream = open(source, limits);
    if (!stream) return std::nullopt;
    std::string bytes(static_cast<std::size_t>(stream->size()), '\0');
    std::size_t done = 0;
    while (done < bytes.size()) {
        const auto count = std::min(stream->max_read_bytes(), bytes.size() - done);
        if (stream->read_at(done, bytes.data() + done, count) != count)
            throw std::runtime_error("file copy source returned a short read inside its extent");
        done += count;
    }
    const auto amount = bytes.size();
    impl_->writable->replace(target, std::move(bytes));
    return amount;
}
std::unique_ptr<ResourceFileSource> ResourceFileService::open_file_source(std::string_view path,
                                                                      ResourceStreamLimits limits) const {
    impl_->check_thread();
    detail::validate_stream_limits(limits);
    const auto key = resource_key(path);
    if (impl_->writable && impl_->writable->contains(key)) {
        // The shared ordinary-source adapter calls this service's bounded
        // owned-stream branch, never the store's unbounded whole-read fallback.
        return Resources::open_file_source(key, limits);
    }
    // A decoded stream cache cannot serve a mutable decryption setting or a
    // pack backing cursor. Ask the original provider for its owned source.
    return impl_->readonly->open_file_source(key, limits);
}
std::optional<std::int64_t> ResourceFileService::modified_time_unix_seconds(std::string_view path) const {
    impl_->check_thread();
    const auto key = resource_key(path);
    if (impl_->writable && impl_->writable->contains(key)) {
        const auto time = impl_->writable->modified_time_unix_seconds(key);
        if (!time) throw std::logic_error("this owned resource has no timestamp metadata");
        return time;
    }
    return impl_->readonly->modified_time_unix_seconds(key);
}
std::unique_ptr<ResourceStream> ResourceFileService::open_sibling(std::string_view path,
        std::string_view suffix, ResourceStreamLimits limits, EngineCharset charset) const {
    impl_->check_thread();
    detail::validate_stream_limits(limits);
    constexpr std::size_t maximum_name_bytes = 16 * 1024;
    if (path.size() > maximum_name_bytes)
        throw std::length_error("resource companion source name exceeds byte budget");
    if (c_prefix(path).empty())
        throw std::invalid_argument("resource companion requires a nonempty source filename");
    if (suffix.empty() || suffix.size() > maximum_name_bytes
        || suffix.find_first_of("/\\\0", 0, 3) != suffix.npos)
        throw std::invalid_argument("resource companion suffix must be a nonempty basename suffix");
    ResourceFileName filename(c_prefix(path), charset, true);
    auto sibling = filename.without_extension();
    if (suffix.size() > maximum_name_bytes - sibling.size())
        throw std::length_error("resource companion name exceeds byte budget");
    sibling.append(suffix.data(), suffix.size());
    const auto optimized = ResourceFileName(sibling, charset, true).optimized();
    return open(resource_key(engine_to_utf8(charset, optimized, {maximum_name_bytes, 1024})), limits);
}
std::optional<std::int64_t> ResourceFileService::save_modified_time_unix_seconds(std::string_view path) const {
    impl_->check_thread();
    if (!impl_->writable) throw std::logic_error("file_update_time requires an explicit isolated save root");
    const auto key = IsolatedFileStore::key(path);
    if (!impl_->writable->contains(key)) return std::nullopt;
    const auto time = impl_->writable->modified_time_unix_seconds(key);
    if (!time) throw std::logic_error("this save-root file has no timestamp metadata");
    return time;
}
bool ResourceFileService::remove(std::string_view target) {
    impl_->check_thread();
    if (!impl_->writable) throw std::logic_error("file delete requires an explicit isolated store");
    return impl_->writable->remove(target);
}
void ResourceFileService::clear_cache() {
    impl_->check_thread();
    impl_->cache.clear();
    impl_->cached_bytes = 0;
}
ResourceFileCacheStats ResourceFileService::cache_stats() const {
    impl_->check_thread();
    return {impl_->cache.size(), impl_->cached_bytes};
}
FileCommandResult consume_file_command(const ScriptTag& tag, ResourceFileService& files,
        const FileResourcePathResolver& resolve_source) {
    if (tag.name != "file") throw std::invalid_argument("file consumer requires its actual command name");
    validate_tag(tag);
    const auto& command = required(tag, "command");
    if (command == "copy") {
        allowed(tag, FileCommandOperation::copy);
        const auto destination = IsolatedFileStore::key(c_prefix(required(tag, "dst")));
        const auto source = c_prefix(required(tag, "src"));
        auto resolved = resolve_source ? resolve_source(source) : std::optional<std::string>(resource_key(source));
        if (!resolved) return {FileCommandOperation::copy, false, 0};
        const auto amount = files.copy(*resolved, destination);
        return {FileCommandOperation::copy, static_cast<bool>(amount), amount.value_or(0)};
    }
    if (command == "delete") {
        allowed(tag, FileCommandOperation::remove);
        return {FileCommandOperation::remove, files.remove(c_prefix(required(tag, "target"))), 0};
    }
    if (command == "clear_cache") {
        allowed(tag, FileCommandOperation::clear_cache);
        files.clear_cache();
        return {FileCommandOperation::clear_cache, true, 0};
    }
    throw std::invalid_argument("unsupported file command selector: " + command);
}
}
