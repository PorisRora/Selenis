// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/packs.hpp"
#include "selenis/resource_file.hpp"
#include "resource_io.hpp"
#include "pack_index.hpp"
#include "pf8_payload.hpp"
#include "resource_stream.hpp"
#include <algorithm>
#include <fstream>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <system_error>
#ifdef __ANDROID__
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace selenis {
namespace {
void validate_file_limits(const FilePackLimits& limits) {
    if (!limits.max_archive_bytes || !limits.max_index_bytes || !limits.max_files || !limits.max_read_bytes)
        throw std::invalid_argument("file pack limits must be positive");
}
void seek(std::ifstream& file, std::uint64_t offset) {
    if (offset > static_cast<std::uint64_t>(std::numeric_limits<std::streamoff>::max()))
        throw std::length_error("pack file offset exceeds stream range");
    file.clear();
    file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!file) throw std::runtime_error("pack file seek failed");
}
#ifdef __ANDROID__
struct DocumentHandle {
    int fd = -1;
    DocumentHandle() = default;
    DocumentHandle(const DocumentHandle&) = delete;
    DocumentHandle& operator=(const DocumentHandle&) = delete;
    ~DocumentHandle() { if (fd >= 0) ::close(fd); }
};
#endif
}
struct FilePackResources::Impl {
    explicit Impl(const std::filesystem::path& path, FilePackLimits selected_limits) : limits(selected_limits) {
        validate_file_limits(limits);
        const auto status = std::filesystem::symlink_status(path);
        if (std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status))
            throw std::invalid_argument("explicit pack must be a regular non-symlink file");
        const auto resolved = std::filesystem::canonical(path);
        selected_path = resolved.generic_u8string();
        file.open(resolved, std::ios::binary);
        if (!file) throw std::runtime_error("cannot open pack file in explicit mount");
        file.seekg(0,std::ios::end);
        const auto end = file.tellg();
        if (end < 0) throw std::runtime_error("pack file size query failed");
        archive_size = static_cast<std::uint64_t>(end);
        load_index();
    }
#ifdef __ANDROID__
    Impl(int fd, std::string display_name, FilePackLimits selected_limits) : limits(selected_limits) {
        validate_file_limits(limits);
        if (fd < 0) throw std::invalid_argument("invalid pack document descriptor");
        // Some SAF providers grant a descriptor without granting a second open
        // through /proc. Positional reads also preserve the caller's file offset.
        selected_path = std::move(display_name);
        do { document.fd = ::fcntl(fd,F_DUPFD_CLOEXEC,0); } while (document.fd < 0 && errno == EINTR);
        if (document.fd < 0) throw std::runtime_error("cannot retain pack document descriptor");
        struct stat64 st{};
        if (::fstat64(document.fd,&st) || st.st_size < 0 || !S_ISREG(st.st_mode))
            throw std::invalid_argument("pack document needs a seekable file of known size");
        archive_size = static_cast<std::uint64_t>(st.st_size);
        load_index();
    }
    DocumentHandle document;
#endif
    std::size_t read_at(std::uint64_t position, char* destination, std::size_t amount) const {
#ifdef __ANDROID__
        if (document.fd >= 0) {
            std::size_t used = 0;
            while (used < amount) {
                const auto part=std::min(amount-used,static_cast<std::size_t>(std::numeric_limits<ssize_t>::max()));
                const auto n=::pread64(document.fd,destination+used,part,static_cast<off64_t>(position+used));
                if (n < 0 && errno == EINTR) continue;
                if (n < 0) throw std::runtime_error("pack document positional read failed");
                if (n == 0) break;
                used+=static_cast<std::size_t>(n);
            }
            return used;
        }
#endif
        seek(file,position);
        file.read(destination,static_cast<std::streamsize>(amount));
        if (file.bad()) throw std::runtime_error("pack backing read failed");
        return static_cast<std::size_t>(file.gcount());
    }
    std::string index_bytes_at(std::uint64_t position, std::size_t amount) const {
        if (amount > static_cast<std::uint64_t>(std::numeric_limits<std::streamsize>::max()))
            throw std::length_error("pack index exceeds stream read range");
        std::string bytes(amount,'\0');
        if (amount && read_at(position,bytes.data(),amount)!=amount)
            throw std::runtime_error("pack header or index read was truncated");
        return bytes;
    }
    void load_index() {
        if (archive_size > limits.max_archive_bytes)
            throw std::length_error("pack archive byte limit exceeded");
        if (archive_size < 7) throw std::invalid_argument("truncated pack header");
        const auto header = detail::decode_pack_header(index_bytes_at(0,7), archive_size, limits.max_index_bytes);
        format = header.format;
        index_size = header.index_bytes;
        auto bytes = index_bytes_at(7,index_size);
        index = detail::decode_pack_index(format, bytes, archive_size, limits.max_files,
                                          archive_size, archive_size, true);
    }
    void read_record(const detail::PackRecord& record, std::uint64_t offset,
                     char* destination, std::size_t amount) const {
        if (offset > record.amount || amount > record.amount - offset)
            throw std::out_of_range("pack member read exceeds extent");
        if (amount > limits.max_read_bytes || amount > static_cast<std::uint64_t>(std::numeric_limits<std::streamsize>::max()))
            throw std::length_error("pack member read byte limit exceeded");
        if (!amount) return;
        std::lock_guard<std::mutex> lock(mutex);
        if (io.payload_read_calls == std::numeric_limits<std::uint64_t>::max()
            || amount > std::numeric_limits<std::uint64_t>::max() - io.payload_bytes_read)
            throw std::length_error("pack payload accounting limit exceeded");
        const auto consumed = read_at(record.offset+offset,destination,amount);
        ++io.payload_read_calls;
        if (consumed > 0) io.payload_bytes_read += static_cast<std::uint64_t>(consumed);
        if (consumed != amount)
            throw std::runtime_error("pack member file read was truncated");
        if (format == PackFormat::pf8)
            detail::xor_pf8_payload(destination, amount, index.mask, offset);
    }
    std::size_t read_raw(std::uint64_t offset, void* destination, std::size_t amount) const {
        if (offset > archive_size || amount > archive_size - offset)
            throw std::out_of_range("pack backing read exceeds archive extent");
        if (amount > limits.max_read_bytes || amount > static_cast<std::uint64_t>(std::numeric_limits<std::streamsize>::max()))
            throw std::length_error("pack backing read byte limit exceeded");
        if (!amount) return 0;
        std::lock_guard<std::mutex> lock(mutex);
        if (io.payload_read_calls == std::numeric_limits<std::uint64_t>::max()
            || amount > std::numeric_limits<std::uint64_t>::max() - io.payload_bytes_read)
            throw std::length_error("pack payload accounting limit exceeded");
        const auto consumed = read_at(offset,static_cast<char*>(destination),amount);
        ++io.payload_read_calls;
        if (consumed > 0) io.payload_bytes_read += static_cast<std::uint64_t>(consumed);
        // The engine cursor path exposes actual short physical bytes. Existing
        // ResourceStream/read_range retain their stricter fixed-extent contract.
        return consumed;
    }
    std::optional<std::string> read(std::string_view path, std::uint64_t offset,
                                     std::optional<std::size_t> count) const {
        const auto found = index.files.find(detail::utf8_pack_key(path));
        if (found == index.files.end()) return std::nullopt;
        const auto& record = found->second;
        if (offset > record.amount) throw std::out_of_range("pack member read starts outside extent");
        const auto amount = count ? static_cast<std::uint64_t>(*count) : record.amount;
        if (amount > record.amount - offset)
            throw std::out_of_range("pack member read exceeds extent");
        if (amount > limits.max_read_bytes || amount > static_cast<std::uint64_t>(std::numeric_limits<std::streamsize>::max()))
            throw std::length_error("pack member read byte limit exceeded");
        if (!amount) return std::string{};
        std::string result(static_cast<std::size_t>(amount), '\0');
        read_record(record, offset, result.data(), result.size());
        return result;
    }
    class Stream final : public ResourceStream {
    public:
        Stream(std::shared_ptr<Impl> owner, detail::PackRecord record, ResourceStreamLimits limits)
            : ResourceStream(record.amount, limits), owner_(std::move(owner)), record_(record) {}
    private:
        void read_chunk(std::uint64_t offset, char* destination, std::size_t count) const override {
            owner_->read_record(record_, offset, destination, count);
        }
        std::shared_ptr<Impl> owner_;
        detail::PackRecord record_;
    };
    FilePackLimits limits;
    std::string selected_path;
    PackFormat format = PackFormat::pf6;
    std::uint64_t archive_size = 0;
    std::size_t index_size = 0;
    detail::PackIndex index;
    mutable std::ifstream file;
    mutable std::mutex mutex;
    mutable FilePackStats io;
};
FilePackResources::FilePackResources(const std::filesystem::path& path, FilePackLimits limits)
    : impl_(std::make_shared<Impl>(path, limits)) {}
#ifdef __ANDROID__
FilePackResources::FilePackResources(int fd, std::string display_name, FilePackLimits limits)
    : impl_(std::make_shared<Impl>(fd, std::move(display_name), limits)) {}
#endif
FilePackResources::~FilePackResources() = default;
std::optional<std::string> FilePackResources::read(std::string_view path) const { return impl_->read(path, 0, std::nullopt); }
std::optional<std::string> FilePackResources::read_range(std::string_view path, std::uint64_t offset,
                                                      std::size_t count) const {
    return impl_->read(path, offset, count);
}
bool FilePackResources::any_indexed_file(const NamePredicate& matches) const {
    for (const auto& item : impl_->index.files) if (matches(item.first)) return true;
    return false;
}
bool FilePackResources::contains(std::string_view path) const {
    return impl_->index.files.find(detail::utf8_pack_key(path)) != impl_->index.files.end();
}
std::optional<ImmutableResourceIdentity> FilePackResources::immutable_identity(std::string_view path) const {
    auto key = detail::utf8_pack_key(path);
    if (impl_->index.files.find(key) == impl_->index.files.end()) return std::nullopt;
    // The fixed-handle provider already requires an unchanged backing file.
    return ImmutableResourceIdentity{impl_, std::move(key)};
}
std::optional<PackMemberExtent> FilePackResources::member_extent(std::string_view path) const {
    const auto found = impl_->index.files.find(detail::utf8_pack_key(path));
    if (found == impl_->index.files.end()) return std::nullopt;
    return PackMemberExtent{found->second.offset, found->second.amount};
}
std::unique_ptr<ResourceStream> FilePackResources::open(std::string_view path, ResourceStreamLimits limits) const {
    detail::validate_stream_limits(limits);
    const auto found = impl_->index.files.find(detail::utf8_pack_key(path));
    if (found == impl_->index.files.end()) return {};
    if (limits.max_read_bytes > impl_->limits.max_read_bytes)
        limits.max_read_bytes = impl_->limits.max_read_bytes;
    return std::make_unique<Impl::Stream>(impl_, found->second, limits);
}
std::unique_ptr<ResourceStream> FilePackResources::open_pack_member(std::string_view path) const {
    const auto found = impl_->index.files.find(detail::utf8_pack_key(path));
    if (found == impl_->index.files.end()) return {};
    const auto& record = found->second;
    if (record.amount > impl_->limits.max_read_bytes
        || record.amount > static_cast<std::uint64_t>(std::numeric_limits<std::streamsize>::max()))
        throw std::length_error("pack member read byte limit exceeded");
    ResourceStreamLimits limits;
    limits.max_file_bytes = impl_->limits.max_read_bytes;
    limits.max_read_bytes = impl_->limits.max_read_bytes;
    return std::make_unique<Impl::Stream>(impl_, record, limits);
}
std::unique_ptr<ResourceFileSource> FilePackResources::open_file_source(std::string_view path,
                                                                      ResourceStreamLimits limits) const {
    detail::validate_stream_limits(limits);
    const auto found = impl_->index.files.find(detail::utf8_pack_key(path));
    if (found == impl_->index.files.end()) return {};
    const auto record = found->second;
    if (record.amount > limits.max_file_bytes) throw std::length_error("pack member exceeds file byte budget");
    auto source = std::make_unique<ResourceFileSource>();
    source->backing_bytes = impl_->archive_size;
    source->member_offset = record.offset;
    source->member_bytes = record.amount;
    source->pack_member = true;
    source->selected_path = impl_->selected_path;
    source->max_read_bytes = std::min(limits.max_read_bytes, impl_->limits.max_read_bytes);
    if (impl_->format == PackFormat::pf8) source->mask = impl_->index.mask;
    source->read_at = [owner = impl_, budget = source->max_read_bytes](std::uint64_t offset, void* target, std::size_t count) {
        if (count > budget) throw std::length_error("pack backing read exceeds selected request budget");
        if (count && !target) throw std::invalid_argument("pack backing read destination is null");
        return owner->read_raw(offset, target, count);
    };
    return source;
}
bool FilePackResources::get_file_list(std::vector<std::string>& output, ResourceLimits limits) const {
    detail::validate_limits(limits);
    if (impl_->index.files.size() > limits.max_files)
        throw std::length_error("pack filename count budget exceeded");
    std::size_t bytes = 0;
    for (const auto& item : impl_->index.files) {
        if (item.first.size() > limits.max_file_bytes || item.first.size() > limits.max_total_bytes - bytes)
            throw std::length_error("pack filename byte budget exceeded");
        bytes += item.first.size();
    }
    std::vector<std::string> candidate;
    candidate.reserve(impl_->index.files.size());
    for (const auto& item : impl_->index.files) candidate.push_back(item.first);
    output.swap(candidate);
    return true;
}
PackFormat FilePackResources::format() const noexcept { return impl_->format; }
std::size_t FilePackResources::file_count() const noexcept { return impl_->index.files.size(); }
std::uint64_t FilePackResources::byte_count() const noexcept { return impl_->index.byte_count; }
std::uint64_t FilePackResources::archive_bytes() const noexcept { return impl_->archive_size; }
std::size_t FilePackResources::index_bytes() const noexcept { return impl_->index_size; }
FilePackStats FilePackResources::stats() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->io;
}
std::shared_ptr<const FilePackResources> open_pack(const std::filesystem::path& path, FilePackLimits limits) {
    return std::make_shared<FilePackResources>(path, limits);
}
bool pack_file_list(const std::filesystem::path& archive, std::vector<std::string>& output,
                    FilePackLimits source_limits, ResourceLimits output_limits) {
    validate_file_limits(source_limits);
    detail::validate_limits(output_limits);
    if (!archive.is_absolute()) throw std::invalid_argument("pack filename enumeration requires an explicit absolute archive");
    std::error_code error;
    const auto status = std::filesystem::symlink_status(archive, error);
    if (error == std::errc::no_such_file_or_directory || error == std::errc::not_a_directory
        || (!error && !std::filesystem::exists(status))) return false;
    if (error) throw std::runtime_error("pack filename source status query failed");
    FilePackResources selected(archive, source_limits);
    return selected.get_file_list(output, output_limits);
}
}
