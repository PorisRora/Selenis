// SPDX-License-Identifier: GPL-3.0-or-later
#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A000002
#endif
#endif
#include "selenis/isolated_file_store.hpp"
#include "selenis/lua_pluto.hpp"
#include "resource_stream.hpp"
#include "sha1.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <exception>
#include <map>
#include <set>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <dirent.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace selenis {
namespace {
constexpr std::string_view metadata_prefix = ".selenis-isolated-";
constexpr std::string_view marker_name = ".selenis-isolated-owner";
constexpr std::string_view lease_name = ".selenis-isolated-lock";
constexpr std::string_view marker_header = "Selenis isolated store\n1\n";
constexpr std::string_view slot_journal_name = ".selenis-isolated-slot-journal";
constexpr std::string_view slot_journal_stage = ".selenis-isolated-slot-journal-stage";
constexpr std::string_view slot_data_stage = ".selenis-isolated-slot-data-stage";
constexpr std::string_view slot_owner_stage = ".selenis-isolated-slot-owner-stage";
constexpr std::string_view group_journal_header = "Selenis file transaction\n1\n";
constexpr std::size_t maximum_group_replacements = 5; // Bound general grouped replacements.
using CommitPoint = IsolatedFileStore::SlotCommitPoint;
using CommitObserver = std::function<void(CommitPoint)>;
using Replacement = IsolatedFileStore::Replacement;
using ReplacementObserver = IsolatedFileStore::ReplacementObserver;
void observe(const CommitObserver& observer, CommitPoint point) { if (observer) observer(point); }
std::string bytes_sha1(std::string_view bytes) {
    uint32_t digest[5];
    std::string buffer;
    uint64_t transforms = 0;
    reset(digest, buffer, transforms);
    std::size_t offset = 0;
    while (bytes.size() - offset >= BLOCK_BYTES) {
        uint32_t block[BLOCK_INTS];
        const auto* ptr = reinterpret_cast<const unsigned char*>(bytes.data() + offset);
        for (std::size_t i = 0; i < BLOCK_INTS; ++i) {
            const auto* p = ptr + 4 * i;
            block[i] = static_cast<uint32_t>(p[3])
                     | (static_cast<uint32_t>(p[2]) << 8)
                     | (static_cast<uint32_t>(p[1]) << 16)
                     | (static_cast<uint32_t>(p[0]) << 24);
        }
        transform(digest, block, transforms);
        offset += BLOCK_BYTES;
    }
    buffer.assign(bytes.data() + offset, bytes.size() - offset);
    const uint64_t total_bits = (transforms * BLOCK_BYTES + buffer.size()) * 8;
    buffer += static_cast<char>(0x80);
    const std::size_t orig_size = buffer.size();
    while (buffer.size() < BLOCK_BYTES) buffer += static_cast<char>(0x00);
    uint32_t block[BLOCK_INTS];
    buffer_to_block(buffer, block);
    if (orig_size > BLOCK_BYTES - 8) {
        transform(digest, block, transforms);
        for (std::size_t i = 0; i < BLOCK_INTS - 2; ++i) block[i] = 0;
    }
    block[BLOCK_INTS - 1] = static_cast<uint32_t>(total_bits);
    block[BLOCK_INTS - 2] = static_cast<uint32_t>(total_bits >> 32);
    transform(digest, block, transforms);
    static constexpr char hex_digits[] = "0123456789abcdef";
    std::string result(40, '0');
    for (std::size_t i = 0; i < 5; ++i) {
        for (unsigned j = 0; j < 8; ++j)
            result[i * 8 + j] = hex_digits[(digest[i] >> ((7 - j) * 4)) & 0x0fu];
    }
    return result; // Integrity only, never authentication of an owned root.
}
void append_u64(std::string& output, std::uint64_t value) {
    for (unsigned byte = 0; byte < 8; ++byte) output.push_back(static_cast<char>(value >> (byte * 8)));
}
std::size_t bounded_add(std::size_t a, std::size_t b, std::size_t limit) {
    if (a > limit || b > limit - a) throw std::length_error("slot transaction peak byte budget exceeded");
    return a + b;
}
void append_u32(std::string& output, std::size_t value) {
    if (value > UINT32_MAX) throw std::length_error("isolated manifest integer overflow");
    for (unsigned byte = 0; byte < 4; ++byte) output.push_back(static_cast<char>(value >> (byte * 8)));
}
void append_key(std::string& output, std::string_view key) {
    append_u32(output, key.size()); output.append(key);
}
class ManifestReader {
public:
    explicit ManifestReader(std::string_view bytes) : bytes_(bytes) {
        if (bytes.substr(0, marker_header.size()) != marker_header)
            throw std::invalid_argument("isolated owner marker format/version differs");
        bytes_.remove_prefix(marker_header.size());
    }
    std::uint32_t u32() {
        if (bytes_.size() < 4) throw std::invalid_argument("truncated isolated owner marker");
        std::uint32_t value = 0;
        for (unsigned byte = 0; byte < 4; ++byte)
            value |= static_cast<std::uint32_t>(static_cast<unsigned char>(bytes_[byte])) << (byte * 8);
        bytes_.remove_prefix(4); return value;
    }
    std::string key() {
        const auto count = u32();
        if (!count || count > 1024 || count > bytes_.size())
            throw std::invalid_argument("isolated owner marker key length is invalid");
        std::string value(bytes_.substr(0, count)); bytes_.remove_prefix(count);
        if (IsolatedFileStore::key(value) != value)
            throw std::invalid_argument("isolated owner marker key is not canonical");
        return value;
    }
    bool finished() const { return bytes_.empty(); }
private:
    std::string_view bytes_;
};
struct ManifestContents {
    std::set<std::string> directories, files;
};
ManifestContents manifest_contents(std::string_view bytes, std::size_t count_limit) {
    ManifestReader reader(bytes);
    const auto directories = reader.u32(), files = reader.u32();
    if (directories > count_limit || files > count_limit)
        throw std::length_error("slot transaction manifest count exceeds budget");
    ManifestContents result;
    const auto read_keys = [&](std::uint32_t count, std::set<std::string>& keys) {
        std::string previous;
        for (std::uint32_t i = 0; i < count; ++i) {
            auto key = reader.key();
            if (!previous.empty() && key <= previous) throw std::invalid_argument("slot manifest keys are not unique/sorted");
            const auto slash = key.find_last_of('/');
            if (slash != key.npos && !result.directories.count(key.substr(0, slash)))
                throw std::invalid_argument("slot manifest omits parent directory");
            if (&keys == &result.files && result.directories.count(key))
                throw std::invalid_argument("slot manifest file conflicts with directory");
            previous = key; keys.insert(std::move(key));
        }
    };
    read_keys(directories, result.directories); read_keys(files, result.files);
    if (!reader.finished()) throw std::invalid_argument("trailing slot owner manifest bytes");
    return result;
}
std::string manifest_bytes(const ManifestContents& contents) {
    std::string result(marker_header);
    append_u32(result, contents.directories.size()); append_u32(result, contents.files.size());
    for (const auto& key : contents.directories) append_key(result, key);
    for (const auto& key : contents.files) append_key(result, key);
    return result;
}
class SlotJournalReader {
public:
    explicit SlotJournalReader(std::string_view bytes) : remaining_(bytes) {}
    std::string_view take(std::size_t count) {
        if (count > remaining_.size()) throw std::invalid_argument("truncated slot transaction journal");
        const auto value = remaining_.substr(0, count); remaining_.remove_prefix(count); return value;
    }
    std::uint64_t integer(unsigned width) {
        const auto bytes = take(width); std::uint64_t value = 0;
        for (unsigned i = 0; i < width; ++i)
            value |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[i])) << (i * 8);
        return value;
    }
    std::string_view string(std::size_t limit) {
        const auto size = integer(4);
        if (size > limit) throw std::length_error("slot journal member byte budget exceeded");
        return take(static_cast<std::size_t>(size));
    }
    bool finished() const { return remaining_.empty(); }
private:
    std::string_view remaining_;
};
struct FileReplacementView {
    std::string key;
    bool prior_exists = false;
    std::size_t prior_size = 0;
    std::string_view prior_sha1, bytes;
};
struct ReplacementJournalView {
    std::string_view old_manifest, new_manifest;
    std::vector<FileReplacementView> files;
};
std::string_view checked_journal_payload(std::string_view bytes, std::string_view header) {
    if (bytes.size() < header.size() + 40 || bytes.substr(0, header.size()) != header
        || bytes.substr(bytes.size() - 40) != bytes_sha1(bytes.substr(0, bytes.size() - 40)))
        throw std::invalid_argument("isolated journal format/integrity differs");
    return bytes.substr(header.size(), bytes.size() - header.size() - 40);
}
ReplacementJournalView replacement_journal_view(std::string_view bytes, std::size_t manifest_limit,
    const ResourceLimits& limits) {
    SlotJournalReader reader(checked_journal_payload(bytes, group_journal_header));
    ReplacementJournalView result;
    result.old_manifest = reader.string(manifest_limit);
    result.new_manifest = reader.string(manifest_limit);
    const auto count = reader.integer(4);
    if (!count || count > maximum_group_replacements)
        throw std::length_error("isolated file transaction count exceeds budget");
    result.files.reserve(static_cast<std::size_t>(count));
    auto membership = manifest_contents(result.old_manifest, limits.max_files);
    std::set<std::string> distinct;
    for (std::size_t index = 0; index < count; ++index) {
        FileReplacementView file;
        file.key = std::string(reader.string(1024));
        if (IsolatedFileStore::key(file.key) != file.key || !distinct.insert(file.key).second)
            throw std::invalid_argument("isolated file transaction destination is invalid or repeated");
        const auto present = reader.integer(1);
        const auto prior_size = reader.integer(8);
        if (present > 1 || (!present && prior_size) || prior_size > limits.max_file_bytes)
            throw std::invalid_argument("isolated file transaction has an invalid prior extent");
        file.prior_exists = present != 0;
        file.prior_size = static_cast<std::size_t>(prior_size);
        file.prior_sha1 = reader.take(40);
        const auto size = reader.integer(8);
        if (size > limits.max_file_bytes)
            throw std::length_error("isolated file transaction value exceeds per-file budget");
        file.bytes = reader.take(static_cast<std::size_t>(size));
        const auto slash = file.key.find_last_of('/');
        if (bool(membership.files.count(file.key)) != file.prior_exists || membership.directories.count(file.key)
            || (slash != file.key.npos && !membership.directories.count(file.key.substr(0, slash))))
            throw std::invalid_argument("isolated file transaction destination differs from prior manifest");
        membership.files.insert(file.key);
        result.files.push_back(std::move(file));
    }
    if (!reader.finished() || manifest_bytes(membership) != result.new_manifest)
        throw std::invalid_argument("isolated file transaction changes unrelated owner membership");
    if (membership.files.size() > limits.max_files)
        throw std::length_error("isolated file transaction exceeds file count budget");
    return result;
}
void validate_limits(const ResourceLimits& limits) {
    if (!limits.max_file_bytes || limits.max_file_bytes > 64 * 1024 * 1024
        || !limits.max_total_bytes || limits.max_total_bytes > 64 * 1024 * 1024
        || !limits.max_files || limits.max_files > capacity::resource_files)
        throw std::invalid_argument("isolated store limits exceed project bounds");
}
[[noreturn]] void system_failure(const char* operation) {
#ifdef _WIN32
    throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), operation);
#else
    throw std::system_error(errno, std::generic_category(), operation);
#endif
}
struct NativeHandle {
#ifdef _WIN32
    HANDLE value = INVALID_HANDLE_VALUE;
    explicit NativeHandle(HANDLE handle) : value(handle) {}
    ~NativeHandle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
#else
    int value = -1;
    explicit NativeHandle(int handle) : value(handle) {}
    ~NativeHandle() { if (value >= 0) ::close(value); }
#endif
    NativeHandle(const NativeHandle&) = delete;
    NativeHandle& operator=(const NativeHandle&) = delete;
};
using Native = std::unique_ptr<NativeHandle>;
#ifdef _WIN32
Native pin_directory(const std::filesystem::path& path) {
    Native handle(new NativeHandle(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)));
    if (handle->value == INVALID_HANDLE_VALUE) system_failure("pin isolated directory");
    BY_HANDLE_FILE_INFORMATION information{};
    if (!GetFileInformationByHandle(handle->value, &information)) system_failure("inspect isolated directory");
    if (!(information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        || information.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        throw std::invalid_argument("isolated directory must not be a reparse point");
    return handle;
}
#else
Native open_directory_at(int parent, const std::string& name) {
    Native handle(new NativeHandle(::openat(parent, name.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW)));
    if (handle->value < 0) system_failure("pin isolated directory");
    return handle;
}
void lock_store_lease(int fd) {
    int result;
    do { result = ::flock(fd, LOCK_EX | LOCK_NB); } while (result < 0 && errno == EINTR);
    if (result == 0) return;
#if defined(F_OFD_SETLK)
    // Android shared storage can support file-description locks while rejecting flock.
    // A competing description must fail, even if it belongs to this same process.
    if (errno == ENOSYS || errno == EOPNOTSUPP) {
        struct flock lock{};
        lock.l_type = F_WRLCK;
        lock.l_whence = SEEK_SET;
        do { result = ::fcntl(fd, F_OFD_SETLK, &lock); } while (result < 0 && errno == EINTR);
        if (result == 0) return;
    }
#endif
    system_failure("acquire isolated directory owner lease");
}
#endif

// Directory and file operations use pinned identities and one owned namespace.
struct DirectoryBackend {
    std::filesystem::path root_path;
    Native root;
    Native lease, marker;
    std::map<std::string, Native> directories;
    std::set<std::string> owned_files;
    std::vector<Native> ancestors;
    std::size_t maximum_directories;
    std::uint64_t temporary_sequence = 0;
    std::uint64_t flush_calls = 0;
    std::uint64_t flush_us = 0;
    std::string marker_bytes;
    std::optional<std::string> shared_save_directory;

    DirectoryBackend(const std::filesystem::path& requested, std::size_t directory_limit, bool creating = true,
                     std::optional<std::string> shared = {})
        : maximum_directories(directory_limit), shared_save_directory(std::move(shared)) {
        if (!requested.is_absolute() || requested.filename().empty()
            || requested != requested.lexically_normal())
            throw std::invalid_argument("isolated output root must be an explicit absolute directory");
        for (const auto& part : requested)
            if (part == "." || part == "..") throw std::invalid_argument("dot output root component");
        if (requested.u8string().size() > 4096)
            throw std::length_error("isolated output root exceeds path bounds");
        (void)IsolatedFileStore::key(requested.filename().u8string());
        root_path = requested;
#ifdef _WIN32
        if (requested.native().rfind(L"\\\\", 0) == 0)
            throw std::invalid_argument("isolated output root must be on a local drive");
        auto prefix = requested.root_path();
        ancestors.push_back(pin_directory(prefix));
        for (const auto& part : requested.parent_path().relative_path()) {
            prefix /= part;
            ancestors.push_back(pin_directory(prefix));
        }
        if (creating && !CreateDirectoryW(root_path.c_str(), nullptr)) system_failure("create new isolated root");
        try { root = pin_directory(root_path); }
        catch (...) { if (creating) RemoveDirectoryW(root_path.c_str()); throw; }
#else
#ifdef __ANDROID__
        // Ancestors are traversed by name, never enumerated. Android app data
        // ancestors permit directory search without read access.
#if defined(O_PATH)
        constexpr int ancestor_access = O_PATH;
#elif defined(O_SEARCH)
        constexpr int ancestor_access = O_SEARCH;
#else
        constexpr int ancestor_access = O_RDONLY;
#endif
        constexpr int ancestor_flags = ancestor_access | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW;
        Native parent(new NativeHandle(::open("/", ancestor_flags)));
        if (parent->value < 0) system_failure("pin output root ancestor");
        for (const auto& part : requested.parent_path().relative_path()) {
            Native next(new NativeHandle(::openat(parent->value, part.c_str(), ancestor_flags)));
            if (next->value < 0) system_failure("pin isolated directory ancestor");
            parent = std::move(next);
        }
#else
        Native parent(new NativeHandle(::open("/", O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW)));
        if (parent->value < 0) system_failure("pin output root ancestor");
        for (const auto& part : requested.parent_path().relative_path())
            parent = open_directory_at(parent->value, part.string());
#endif
        const auto name = requested.filename().string();
        if (creating && ::mkdirat(parent->value, name.c_str(), 0700)) system_failure("create new isolated root");
        try { root = open_directory_at(parent->value, name); }
        catch (...) { if (creating) ::unlinkat(parent->value, name.c_str(), AT_REMOVEDIR); throw; }
#endif
        // Acquire the lease before deciding who enrolls a shared root. An interrupted
        // first opener can leave a valid, empty lease without publishing its marker.
        acquire_lease(creating, shared_save_directory.has_value());
        const bool first_shared = shared_save_directory && !creating
            && !std::filesystem::exists(std::filesystem::symlink_status(root_path / std::filesystem::u8path(marker_name)));
        if (first_shared) {
            for (const auto& item : std::filesystem::directory_iterator(root_path)) {
                const auto name = item.path().filename().u8string();
                if (name != lease_name && name.compare(0,metadata_prefix.size(),metadata_prefix)==0)
                    throw std::invalid_argument("incomplete native save directory metadata");
            }
        }
        if (creating || first_shared) {
            marker = create(std::string(marker_name));
            commit_manifest();
        }
    }
    NativeHandle& existing_parent(const std::string& key) {
        const auto slash = key.find_last_of('/');
        if (slash == key.npos) return *root;
        const auto found = directories.find(key.substr(0, slash));
        if (found == directories.end()) throw std::invalid_argument("isolated manifest omits a parent directory");
        return *found->second;
    }
    void acquire_lease(bool creating, bool shared) {
#ifdef _WIN32
        lease.reset(new NativeHandle(CreateFileW((root_path / std::filesystem::u8path(lease_name)).c_str(),
            GENERIC_READ | GENERIC_WRITE, 0, nullptr, shared ? OPEN_ALWAYS : creating ? CREATE_NEW : OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)));
        if (lease->value == INVALID_HANDLE_VALUE) system_failure("acquire isolated directory owner lease");
#else
        lease.reset(new NativeHandle(::openat(root->value, std::string(lease_name).c_str(),
            O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | (shared ? O_CREAT : creating ? O_CREAT | O_EXCL : 0), 0600)));
        if (lease->value < 0) system_failure("open isolated owner lease");
        lock_store_lease(lease->value);
#endif
        verify(*lease);
        if (extent(*lease)) throw std::invalid_argument("isolated owner lease data differs");
    }
    Native open_existing(const std::string& key, bool read_only = false) {
        auto& directory = existing_parent(key);
#ifdef _WIN32
        (void)directory;
        Native result(new NativeHandle(CreateFileW((root_path / std::filesystem::u8path(key)).c_str(),
            read_only ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE | DELETE,
            FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)));
        if (result->value == INVALID_HANDLE_VALUE) system_failure("open manifest-owned isolated file");
#else
        const auto name = key.substr(key.find_last_of('/') + 1);
        Native result(new NativeHandle(::openat(directory.value, name.c_str(),
            (read_only ? O_RDONLY : O_RDWR) | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)));
        if (result->value < 0) system_failure("open manifest-owned isolated file");
#endif
        verify(*result); verify_path(key, *result); return result;
    }
    std::uint64_t extent(NativeHandle& file) {
        verify(file);
#ifdef _WIN32
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file.value, &size)) system_failure("inspect isolated file extent");
        if (size.QuadPart < 0) throw std::invalid_argument("isolated file extent is negative");
        return static_cast<std::uint64_t>(size.QuadPart);
#else
        struct stat information{};
        if (::fstat(file.value, &information)) system_failure("inspect isolated file extent");
        if (information.st_size < 0) throw std::invalid_argument("isolated file extent is negative");
        return static_cast<std::uint64_t>(information.st_size);
#endif
    }
    std::int64_t modified_time_unix_seconds(NativeHandle& file) {
        verify(file);
#ifdef _WIN32
        FILETIME modified{};
        if (!GetFileTime(file.value, nullptr, nullptr, &modified))
            system_failure("inspect isolated file modification time");
        const auto ticks = (std::uint64_t(modified.dwHighDateTime) << 32) | modified.dwLowDateTime;
        return static_cast<std::int64_t>(ticks / 10000000) - 11644473600LL;
#else
        struct stat information{};
        if (::fstat(file.value, &information))
            system_failure("inspect isolated file modification time");
        return static_cast<std::int64_t>(information.st_mtime);
#endif
    }
    std::string read_bytes(NativeHandle& file, std::size_t limit) {
        const auto size = extent(file);
        if (size > limit) throw std::length_error("isolated existing file exceeds byte budget");
        std::string bytes(static_cast<std::size_t>(size), '\0');
#ifdef _WIN32
        LARGE_INTEGER zero{};
        if (!SetFilePointerEx(file.value, zero, nullptr, FILE_BEGIN)) system_failure("seek existing isolated file");
#endif
        std::size_t done = 0;
        while (done < bytes.size()) {
            const auto count = std::min<std::size_t>(65536, bytes.size() - done);
#ifdef _WIN32
            DWORD got = 0;
            if (!ReadFile(file.value, bytes.data() + done, static_cast<DWORD>(count), &got, nullptr))
                system_failure("read existing isolated file");
            if (!got) throw std::runtime_error("existing isolated file was truncated");
#else
            const auto got = ::pread(file.value, bytes.data() + done, count, static_cast<off_t>(done));
            if (got < 0) { if (errno == EINTR) continue; system_failure("read existing isolated file"); }
            if (!got) throw std::runtime_error("existing isolated file was truncated");
#endif
            done += static_cast<std::size_t>(got);
        }
        if (extent(file) != size) throw std::logic_error("existing isolated file extent changed during import");
        return bytes;
    }
    bool matches_bytes(NativeHandle& file, std::string_view expected) {
        if (extent(file) != expected.size()) return false;
        // Verify the complete old value without allocating another slot-sized
        // copy on top of the caller's expected bytes and prepared journal.
        std::array<char, 64 * 1024> buffer;
#ifdef _WIN32
        LARGE_INTEGER zero{};
        if (!SetFilePointerEx(file.value, zero, nullptr, FILE_BEGIN)) system_failure("seek slot prior value");
#endif
        std::size_t done = 0;
        while (done < expected.size()) {
            const auto count = std::min(buffer.size(), expected.size() - done);
#ifdef _WIN32
            DWORD got = 0;
            if (!ReadFile(file.value, buffer.data(), static_cast<DWORD>(count), &got, nullptr))
                system_failure("compare slot prior value");
            if (!got) throw std::runtime_error("slot prior value was truncated");
            const auto size = static_cast<std::size_t>(got);
#else
            const auto got = ::pread(file.value, buffer.data(), count, static_cast<off_t>(done));
            if (got < 0) { if (errno == EINTR) continue; system_failure("compare slot prior value"); }
            if (!got) throw std::runtime_error("slot prior value was truncated");
            const auto size = static_cast<std::size_t>(got);
#endif
            if (std::memcmp(buffer.data(), expected.data() + done, size)) return false;
            done += size;
        }
        return extent(file) == expected.size();
    }
    void verify_path(const std::string& key, NativeHandle& file) {
        verify(file);
        auto& directory = existing_parent(key);
#ifdef _WIN32
        (void)directory;
        Native at_path(new NativeHandle(CreateFileW((root_path / std::filesystem::u8path(key)).c_str(),
            FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr)));
        if (at_path->value == INVALID_HANDLE_VALUE) system_failure("inspect isolated pathname");
        BY_HANDLE_FILE_INFORMATION path_identity{}, owned{};
        if (!GetFileInformationByHandle(at_path->value, &path_identity) || !GetFileInformationByHandle(file.value, &owned))
            system_failure("inspect isolated pathname identity");
        if (path_identity.dwVolumeSerialNumber != owned.dwVolumeSerialNumber
            || path_identity.nFileIndexHigh != owned.nFileIndexHigh || path_identity.nFileIndexLow != owned.nFileIndexLow)
            throw std::logic_error("isolated pathname identity changed");
#else
        struct stat path_identity{}, owned{};
        const auto name = key.substr(key.find_last_of('/') + 1);
        if (::fstatat(directory.value, name.c_str(), &path_identity, AT_SYMLINK_NOFOLLOW) || ::fstat(file.value, &owned))
            system_failure("inspect isolated pathname identity");
        if (path_identity.st_dev != owned.st_dev || path_identity.st_ino != owned.st_ino || !S_ISREG(path_identity.st_mode))
            throw std::logic_error("isolated pathname identity changed");
#endif
    }
    std::size_t marker_limit() const { return marker_header.size() + 8 + maximum_directories * 2 * (4 + 1024); }
    void verify_marker() {
        if (extent(*lease)) throw std::logic_error("isolated owner lease data changed while mounted");
#ifndef _WIN32
        verify_path(std::string(lease_name), *lease);
#endif
        verify_path(std::string(marker_name), *marker);
        if (read_bytes(*marker, marker_limit()) != marker_bytes)
            throw std::logic_error("isolated owner marker changed while mounted");
    }
    void commit_manifest(bool* committed = nullptr) {
        if (committed) *committed = false;
        if (!marker_bytes.empty()) verify_marker();
        std::string bytes(marker_header);
        append_u32(bytes, directories.size()); append_u32(bytes, owned_files.size());
        for (const auto& pair : directories) append_key(bytes, pair.first);
        for (const auto& key : owned_files) append_key(bytes, key);
        bool published = false;
        try { atomic_replace(std::string(marker_name), marker, bytes, &published); }
        catch (...) {
            if (published) {
                marker_bytes.swap(bytes);
                if (committed) *committed = true;
            }
            throw;
        }
        marker_bytes.swap(bytes);
        if (committed) *committed = true;
    }
    void load_manifest(const ResourceLimits& limits) {
        if (!marker) marker = open_existing(std::string(marker_name));
        marker_bytes = read_bytes(*marker, marker_limit());
        ManifestReader reader(marker_bytes);
        const auto directory_count = reader.u32(), file_count = reader.u32();
        if (directory_count > maximum_directories || file_count > maximum_directories)
            throw std::length_error("isolated owner marker count exceeds budget");
        std::string previous;
        for (std::uint32_t index = 0; index < directory_count; ++index) {
            auto key = reader.key();
            if (!previous.empty() && key <= previous) throw std::invalid_argument("isolated owner directory keys are not unique/sorted");
            auto& parent = existing_parent(key);
#ifdef _WIN32
            (void)parent;
            auto pinned = pin_directory(root_path / std::filesystem::u8path(key));
#else
            auto pinned = open_directory_at(parent.value, key.substr(key.find_last_of('/') + 1));
#endif
            previous = key; directories.emplace(std::move(key), std::move(pinned));
        }
        previous.clear();
        for (std::uint32_t index = 0; index < file_count; ++index) {
            auto key = reader.key();
            if ((!previous.empty() && key <= previous) || directories.count(key))
                throw std::invalid_argument("isolated owner file keys are not unique/sorted");
            (void)existing_parent(key);
            previous = key; owned_files.insert(std::move(key));
        }
        if (!reader.finished()) throw std::invalid_argument("trailing isolated owner marker bytes");
        recover_slot(limits);
        if (shared_save_directory) refresh_shared_saves(limits);
        validate_members();
    }
    bool has_header(const std::string& key, std::string_view expected) {
        auto handle = open_existing(key, true);
        std::array<char, 8> bytes{};
        if (expected.size() > bytes.size() || extent(*handle) < expected.size()) return false;
#ifdef _WIN32
        DWORD count = 0;
        if (!ReadFile(handle->value, bytes.data(), static_cast<DWORD>(expected.size()), &count, nullptr))
            system_failure("read native save signature");
#else
        ssize_t count;
        do { count = ::pread(handle->value, bytes.data(), expected.size(), 0); } while (count < 0 && errno == EINTR);
        if (count < 0) system_failure("read native save signature");
#endif
        return static_cast<std::size_t>(count) == expected.size()
            && std::string_view(bytes.data(), expected.size()) == expected;
    }
    void refresh_shared_saves(const ResourceLimits& limits) {
        const auto& scope = *shared_save_directory;
        const auto folder = root_path / std::filesystem::u8path(scope);
        if (!scope.empty() && !std::filesystem::exists(std::filesystem::symlink_status(folder))) return;
        bool added_directory = false;
        std::string prefix;
        for (const auto& part : std::filesystem::u8path(scope)) {
            if (!prefix.empty()) prefix += '/';
            prefix += part.u8string();
            if (directories.count(prefix)) continue;
            const auto path = root_path / std::filesystem::u8path(prefix);
            if (directories.size() >= maximum_directories) throw std::length_error("native save directory count exceeds budget");
#ifdef _WIN32
            auto pinned = pin_directory(path);
#else
            auto pinned = open_directory_at(existing_parent(prefix).value, part.string());
#endif
            directories.emplace(prefix, std::move(pinned));
            added_directory = true;
        }
        auto projected = owned_files;
        std::set<std::string> thumbnails;
        bool found_native_archive = false;
        for (const auto& item : std::filesystem::directory_iterator(folder)) {
            const auto path = item.path().filename();
            if (path.extension() != ".dat" || !std::filesystem::is_regular_file(item.symlink_status())) continue;
            const auto name = path.u8string();
            const auto key = scope.empty() ? name : scope + "/" + name;
            try { if (IsolatedFileStore::key(key) != key) continue; }
            catch (const std::invalid_argument&) { continue; }
            const bool slot = has_header(key, "BOWS");
            if (!slot && !(name == "saveg.dat" && has_header(key,"BOWG"))
                      && !(name == "system.dat" && has_header(key,"BOWX"))) continue;
            projected.insert(key);
            if (projected.size() > limits.max_files) throw std::length_error("native save file count exceeds budget");
            found_native_archive = true;
            if (slot) thumbnails.insert(key.substr(0,key.size()-4));
        }
        // A shared native profile can also contain game-authored Pluto tables. Inspect
        // only unowned .dat files beside a recognized BOW archive, once per import.
        if (found_native_archive) {
            for (const auto& item : std::filesystem::directory_iterator(folder)) {
                const auto file = item.path().filename();
                if (file.extension() != ".dat" || !std::filesystem::is_regular_file(item.symlink_status())) continue;
                const auto name = file.u8string();
                if (name == "saveg.dat" || name == "system.dat") continue;
                const auto key = scope.empty() ? name : scope + "/" + name;
                if (projected.count(key)) continue;
                try { if (IsolatedFileStore::key(key) != key) continue; }
                catch (const std::invalid_argument&) { continue; }
                if (!has_header(key, std::string_view("\x01\0\0\0", 4))) continue;
                auto file_handle = open_existing(key, true);
                const auto limit = std::min({LuaPlutoLimits{}.max_blob_bytes, limits.max_file_bytes, limits.max_total_bytes});
                if (extent(*file_handle) > limit) continue;
                if (LuaPluto::is_native_saved_table(read_bytes(*file_handle, limit))) {
                    projected.insert(key);
                    if (projected.size() > limits.max_files)
                        throw std::length_error("native save file count exceeds budget");
                }
            }
        }
        for (const auto& stem : thumbnails) {
            for (const auto extension : {".png","_l.png",".jpg",".jpeg"}) {
                const std::string key = stem + extension;
                const auto status = std::filesystem::symlink_status(root_path / std::filesystem::u8path(key));
                if (!std::filesystem::is_regular_file(status)) continue;
                const auto magic = std::string_view(extension) == ".png" || std::string_view(extension) == "_l.png" ? std::string_view("\x89PNG\r\n\x1a\n",8)
                                                                         : std::string_view("\xff\xd8\xff",3);
                if (has_header(key, magic)) projected.insert(key);
            }
        }
        for (auto it = projected.begin(); it != projected.end();) {
            const auto path=std::filesystem::u8path(*it);
            const auto ext=path.extension();
            if (path.parent_path().generic_u8string()==scope && (ext==".dat" || ext==".png" || ext==".jpg" || ext==".jpeg")
                && !std::filesystem::exists(std::filesystem::symlink_status(root_path/path))) it=projected.erase(it);
            else ++it;
        }
        if (projected.size() > limits.max_files) throw std::length_error("native save file count exceeds budget");
        if (added_directory || projected != owned_files) {
            std::size_t total = 0;
            for (const auto& key : projected) {
                const auto size=extent(*open_existing(key));
                if (size>limits.max_file_bytes) throw std::length_error("native save exceeds per-file budget");
                total=bounded_add(total,static_cast<std::size_t>(size),limits.max_total_bytes);
            }
            owned_files.swap(projected);
            commit_manifest();
        }
    }
    void validate_members(const std::set<std::string>& optional_files = {}, bool slot_metadata = false) {
        std::set<std::string> seen_files, seen_directories;
        auto inspect = [&](const std::string& prefix, const std::string& name, bool regular, bool directory, bool linked) {
            if (name == "." || name == "..") return;
            const auto key = prefix.empty() ? name : prefix + '/' + name;
            if (shared_save_directory && (prefix == *shared_save_directory
                || (!shared_save_directory->empty() && (prefix.empty()
                    || shared_save_directory->compare(0,prefix.size()+1,prefix+"/")==0)))
                && name.compare(0,metadata_prefix.size(),metadata_prefix)!=0
                && !owned_files.count(key) && !directories.count(key) && !optional_files.count(key)) return;
            if (linked) throw std::invalid_argument("linked member in isolated owned directory");
            if (prefix.empty() && (name == marker_name || name == lease_name)) {
                if (!regular) throw std::invalid_argument("isolated metadata is not a regular file");
                return;
            }
            if (slot_metadata && prefix.empty()
                && (name == slot_journal_name || name == slot_journal_stage || name == slot_data_stage
                    || name == slot_owner_stage)) {
                if (!regular) throw std::invalid_argument("slot metadata is not a regular file");
                return;
            }
            if (directory && directories.count(key)) seen_directories.insert(key);
            else if (regular && owned_files.count(key)) seen_files.insert(key);
            else if (regular && optional_files.count(key)) return;
            else throw std::invalid_argument("unknown/nonregular member in isolated owned directory");
        };
        auto enumerate = [&](const std::string& prefix, NativeHandle& owned_directory) {
#ifdef _WIN32
            (void)owned_directory;
            const auto path = prefix.empty() ? root_path : root_path / std::filesystem::u8path(prefix);
            for (const auto& entry : std::filesystem::directory_iterator(path)) {
                const auto status = entry.symlink_status();
                inspect(prefix, entry.path().filename().u8string(), std::filesystem::is_regular_file(status),
                        std::filesystem::is_directory(status), std::filesystem::is_symlink(status));
            }
#else
            struct CloseDirectory { void operator()(DIR* value) const { if (value) ::closedir(value); } };
            const auto descriptor = ::fcntl(owned_directory.value, F_DUPFD_CLOEXEC, 0);
            if (descriptor < 0) system_failure("duplicate owned directory for enumeration");
            std::unique_ptr<DIR, CloseDirectory> directory(::fdopendir(descriptor));
            if (!directory) { ::close(descriptor); system_failure("enumerate isolated owned directory"); }
            ::rewinddir(directory.get());
            errno = 0;
            while (const auto* entry = ::readdir(directory.get())) {
                const std::string name(entry->d_name);
                if (name != "." && name != "..") {
                    struct stat information{};
                    if (::fstatat(owned_directory.value, name.c_str(), &information, AT_SYMLINK_NOFOLLOW))
                        system_failure("inspect isolated directory member");
                    inspect(prefix, name, S_ISREG(information.st_mode), S_ISDIR(information.st_mode),
                            S_ISLNK(information.st_mode) || (S_ISREG(information.st_mode) && information.st_nlink != 1));
                }
                errno = 0;
            }
            if (errno) system_failure("enumerate isolated owned directory");
#endif
        };
        enumerate("", *root);
        for (const auto& pair : directories) enumerate(pair.first, *pair.second);
        if (seen_files != owned_files || seen_directories.size() != directories.size())
            throw std::invalid_argument("isolated owner manifest member is missing");
        verify_marker();
    }
    NativeHandle& parent(const std::string& key) {
        NativeHandle* directory = root.get();
        std::string prefix;
        std::size_t begin = 0;
        while (true) {
            const auto slash = key.find('/', begin);
            if (slash == key.npos) return *directory;
            const auto name = key.substr(begin, slash - begin);
            if (!prefix.empty()) prefix += '/';
            prefix += name;
            auto found = directories.find(prefix);
            if (found == directories.end()) {
                if (directories.size() >= maximum_directories)
                    throw std::length_error("isolated directory count budget exceeded");
                // Allocate the registration before creating the directory.
                found = directories.emplace(prefix, nullptr).first;
                bool created = false, published = false;
                try {
#ifdef _WIN32
                    const auto path = root_path / std::filesystem::u8path(prefix);
                    if (!CreateDirectoryW(path.c_str(), nullptr)) system_failure("create isolated subdirectory");
                    created = true;
                    found->second = pin_directory(path);
#else
                    if (::mkdirat(directory->value, name.c_str(), 0700)) system_failure("create isolated subdirectory");
                    created = true;
                    found->second = open_directory_at(directory->value, name);
#endif
                    commit_manifest(&published);
                } catch (...) {
                    const auto failure = std::current_exception();
                    // A completed metadata replacement owns this empty directory
                    // even if a later native close reports an error. Keep that
                    // recoverable identity rather than leave a missing member.
                    if (published) std::rethrow_exception(failure);
                    directories.erase(found);
                    if (created) {
#ifdef _WIN32
                        if (!RemoveDirectoryW((root_path / std::filesystem::u8path(prefix)).c_str()))
                            system_failure("rollback owned isolated subdirectory");
#else
                        if (::unlinkat(directory->value, name.c_str(), AT_REMOVEDIR))
                            system_failure("rollback owned isolated subdirectory");
#endif
                    }
                    std::rethrow_exception(failure);
                }
            }
            directory = found->second.get();
            begin = slash + 1;
        }
    }
    Native create(const std::string& key) {
        auto& directory = parent(key);
#ifdef _WIN32
        (void)directory;
        Native handle(new NativeHandle(CreateFileW((root_path / std::filesystem::u8path(key)).c_str(),
            GENERIC_READ | GENERIC_WRITE | DELETE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)));
        if (handle->value == INVALID_HANDLE_VALUE) system_failure("create owned isolated file");
#else
        const auto name = key.substr(key.find_last_of('/') + 1);
        Native handle(new NativeHandle(::openat(directory.value, name.c_str(),
            O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600)));
        if (handle->value < 0) system_failure("create owned isolated file");
#endif
        return handle;
    }
    void verify(NativeHandle& file) {
#ifdef _WIN32
        BY_HANDLE_FILE_INFORMATION information{};
        if (!GetFileInformationByHandle(file.value, &information)) system_failure("inspect owned isolated file");
        if (information.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)
            || information.nNumberOfLinks > 1)
            throw std::logic_error("isolated file has a linked or non-file identity");
#else
        struct stat information{};
        if (::fstat(file.value, &information)) system_failure("inspect owned isolated file");
        if (!S_ISREG(information.st_mode) || information.st_nlink > 1)
            throw std::logic_error("isolated file has a linked or non-file identity");
#endif
    }
    void write_native(NativeHandle& file, std::string_view bytes) {
        verify(file);
#ifdef _WIN32
        LARGE_INTEGER zero{};
        if (!SetFilePointerEx(file.value, zero, nullptr, FILE_BEGIN)) system_failure("seek isolated output");
        std::size_t done = 0;
        while (done < bytes.size()) {
            DWORD written = 0;
            if (!WriteFile(file.value, bytes.data() + done, static_cast<DWORD>(bytes.size() - done), &written, nullptr))
                system_failure("write isolated output");
            if (!written) throw std::runtime_error("isolated output made no progress");
            done += written;
        }
        if (!SetEndOfFile(file.value)) system_failure("flush isolated output");
        const auto flush_start = std::chrono::steady_clock::now();
        const BOOL flushed = FlushFileBuffers(file.value);
        flush_us += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - flush_start).count());
        ++flush_calls;
        if (!flushed) system_failure("flush isolated output");
#else
        std::size_t done = 0;
        while (done < bytes.size()) {
            const auto written = ::pwrite(file.value, bytes.data() + done, bytes.size() - done, static_cast<off_t>(done));
            if (written < 0) { if (errno == EINTR) continue; system_failure("write isolated output"); }
            if (!written) throw std::runtime_error("isolated output made no progress");
            done += static_cast<std::size_t>(written);
        }
        if (::ftruncate(file.value, static_cast<off_t>(bytes.size())))
            system_failure("flush isolated output");
        const auto flush_start = std::chrono::steady_clock::now();
        const int flushed = ::fsync(file.value);
        flush_us += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - flush_start).count());
        ++flush_calls;
        if (flushed) system_failure("flush isolated output");
#endif
    }
    void atomic_replace(const std::string& key, Native& destination, std::string_view bytes, bool* committed = nullptr) {
        if (key != marker_name) verify_marker();
        verify_path(key, *destination);
        if (temporary_sequence == UINT64_MAX) throw std::length_error("isolated temporary sequence exhausted");
        const auto slash = key.find_last_of('/');
        const auto prefix = slash == key.npos ? std::string{} : key.substr(0, slash + 1);
        const auto temporary = prefix + std::string(metadata_prefix) + "tmp-" + std::to_string(++temporary_sequence);
        auto staged = create(temporary);
        bool published = false;
        try {
            write_native(*staged, bytes);
            rename(temporary, key, *staged, destination.get(), &published);
        } catch (...) {
            if (published) {
                destination = std::move(staged);
                if (committed) *committed = true;
            } else {
                const auto failure = std::current_exception();
                try { unlink(temporary, *staged); }
                catch (...) { throw std::runtime_error("failed atomic isolated write left an owned temporary member"); }
                std::rethrow_exception(failure);
            }
            throw;
        }
        destination = std::move(staged);
        if (committed) *committed = true;
    }
    void flush_owned(const std::string& key, Native& file, std::string_view bytes, bool named) {
        if (named) atomic_replace(key, file, bytes);
        // Removing the namespace entry retires its persistence target. Open File
        // views still share the owned bytes until close, but flushing them cannot
        // publish those bytes under any path (including a reused old name).
        else verify(*file);
    }
    void register_file(const std::string& key) {
        verify_marker();
        if (!owned_files.insert(key).second) throw std::logic_error("isolated file is already registered");
        try { commit_manifest(); }
        catch (...) {
            const auto failure = std::current_exception();
            owned_files.erase(key);
            commit_manifest();
            std::rethrow_exception(failure);
        }
    }
    void remove_owned(const std::string& key, NativeHandle& file) {
        verify_marker(); verify_path(key, file);
        owned_files.erase(key);
        bool committed = false;
        try { commit_manifest(&committed); }
        catch (...) {
            const auto failure = std::current_exception();
            owned_files.insert(key);
            if (committed) commit_manifest();
            std::rethrow_exception(failure);
        }
        try { unlink(key, file); }
        catch (...) {
            const auto failure = std::current_exception();
            owned_files.insert(key); commit_manifest();
            std::rethrow_exception(failure);
        }
    }
    void rename_owned(const std::string& from, const std::string& to, NativeHandle& file, bool& published) {
        verify_marker(); verify_path(from, file);
        (void)parent(to); // Persist new owned directories before staging file membership.
        auto staged = owned_files;
        staged.erase(from); staged.insert(to);
        owned_files.swap(staged);
        bool committed = false;
        try { commit_manifest(&committed); }
        catch (...) {
            const auto failure = std::current_exception();
            owned_files.swap(staged);
            if (committed) commit_manifest();
            std::rethrow_exception(failure);
        }
        try { rename(from, to, file, nullptr, &published); }
        catch (...) {
            if (!published) {
                const auto failure = std::current_exception();
                owned_files.swap(staged); commit_manifest();
                std::rethrow_exception(failure);
            }
            throw;
        }
    }
    void unlink(const std::string& key, NativeHandle& file) {
        verify(file);
#ifdef _WIN32
        (void)key;
        FILE_DISPOSITION_INFO information{};
        information.DeleteFile = TRUE;
        if (!SetFileInformationByHandle(file.value, FileDispositionInfo, &information, sizeof(information)))
            system_failure("remove owned isolated file");
#else
        auto& directory = existing_parent(key);
        const auto name = key.substr(key.find_last_of('/') + 1);
        struct stat at_path{}, owned{};
        if (::fstatat(directory.value, name.c_str(), &at_path, AT_SYMLINK_NOFOLLOW)
            || ::fstat(file.value, &owned)) system_failure("inspect isolated removal");
        if (at_path.st_dev != owned.st_dev || at_path.st_ino != owned.st_ino)
            throw std::logic_error("isolated pathname identity changed");
        if (::unlinkat(directory.value, name.c_str(), 0)) system_failure("remove owned isolated file");
#endif
    }
    void rename(const std::string& from, const std::string& to, NativeHandle& file, NativeHandle* target,
                bool* published = nullptr) {
        verify(file);
        auto& destination = parent(to);
#ifdef _WIN32
        (void)destination;
        (void)from;
        if (target) verify(*target);
        Native at_destination(new NativeHandle(CreateFileW(
            (root_path / std::filesystem::u8path(to)).c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr)));
        if (at_destination->value != INVALID_HANDLE_VALUE) {
            BY_HANDLE_FILE_INFORMATION at_path{}, expected{};
            if (!target || !GetFileInformationByHandle(at_destination->value, &at_path)
                || !GetFileInformationByHandle(target->value, &expected)
                || at_path.dwVolumeSerialNumber != expected.dwVolumeSerialNumber
                || at_path.nFileIndexHigh != expected.nFileIndexHigh || at_path.nFileIndexLow != expected.nFileIndexLow)
                throw std::logic_error("isolated destination is not owned");
        } else if (target || GetLastError() != ERROR_FILE_NOT_FOUND) system_failure("inspect isolated rename destination");
        const auto path = (root_path / std::filesystem::u8path(to)).native();
        const auto size = offsetof(FILE_RENAME_INFO, FileName) + (path.size() + 1) * sizeof(wchar_t);
        std::vector<std::uint64_t> buffer((size + sizeof(std::uint64_t) - 1) / sizeof(std::uint64_t));
        FILE_RENAME_INFO information{};
        information.Flags = target ? FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS : 0;
        information.RootDirectory = nullptr;
        information.FileNameLength = static_cast<DWORD>(path.size() * sizeof(wchar_t));
        std::memcpy(buffer.data(), &information, offsetof(FILE_RENAME_INFO, FileName));
        std::memcpy(reinterpret_cast<char*>(buffer.data()) + offsetof(FILE_RENAME_INFO, FileName),
            path.data(), path.size() * sizeof(wchar_t));
        if (!SetFileInformationByHandle(file.value, target ? FileRenameInfoEx : FileRenameInfo,
                                        buffer.data(), static_cast<DWORD>(size)))
            system_failure("rename owned isolated file");
        if (published) *published = true;
#else
        auto& source = parent(from);
        const auto old_name = from.substr(from.find_last_of('/') + 1);
        const auto new_name = to.substr(to.find_last_of('/') + 1);
        struct stat old_path{}, owned{}, new_path{};
        if (::fstatat(source.value, old_name.c_str(), &old_path, AT_SYMLINK_NOFOLLOW)
            || ::fstat(file.value, &owned)) system_failure("inspect isolated rename");
        if (old_path.st_dev != owned.st_dev || old_path.st_ino != owned.st_ino)
            throw std::logic_error("isolated source pathname identity changed");
        if (!::fstatat(destination.value, new_name.c_str(), &new_path, AT_SYMLINK_NOFOLLOW)) {
            struct stat target_identity{};
            if (!target || ::fstat(target->value, &target_identity)
                || new_path.st_dev != target_identity.st_dev || new_path.st_ino != target_identity.st_ino)
                throw std::logic_error("isolated destination is not owned");
            verify(*target);
        } else if (errno != ENOENT || target) system_failure("inspect isolated rename destination");
        Native reopened(new NativeHandle(-1));
        if (::renameat(source.value, old_name.c_str(), destination.value, new_name.c_str()))
            system_failure("rename owned isolated file");
        if (published) *published = true;
        // The retired target descriptor can also delay replacement visibility on
        // mounted filesystems. Logical File views share the owning Entry below.
        int target_close_result = 0, target_close_error = 0;
        if (target) {
            target_close_result = ::close(std::exchange(target->value, -1));
            target_close_error = errno;
        }
        // Mounted filesystems can delay new-name visibility until the old descriptor closes.
        const auto previous = std::exchange(file.value, -1);
        const auto close_result = ::close(previous);
        const auto close_error = errno;
        reopened->value = ::openat(destination.value, new_name.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        if (reopened->value < 0) system_failure("reopen renamed isolated file");
        struct stat renamed{};
        if (::fstat(reopened->value, &renamed)) system_failure("inspect reopened isolated file");
        if (renamed.st_dev != owned.st_dev || renamed.st_ino != owned.st_ino
            || renamed.st_nlink != owned.st_nlink)
            throw std::logic_error("renamed isolated file identity changed");
        verify(*reopened);
        file.value = std::exchange(reopened->value, -1);
        if (close_result) throw std::system_error(close_error, std::generic_category(), "close renamed isolated file");
        if (target_close_result) throw std::system_error(target_close_error, std::generic_category(), "close retired isolated file");
#endif
    }
    Native optional_file(const std::string& key) {
        auto& directory = existing_parent(key);
#ifdef _WIN32
        (void)directory;
        const auto attributes = GetFileAttributesW((root_path / std::filesystem::u8path(key)).c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            if (GetLastError() == ERROR_FILE_NOT_FOUND) return nullptr;
            system_failure("inspect slot transaction member");
        }
#else
        struct stat information{};
        const auto name = key.substr(key.find_last_of('/') + 1);
        if (::fstatat(directory.value, name.c_str(), &information, AT_SYMLINK_NOFOLLOW)) {
            if (errno == ENOENT) return nullptr;
            system_failure("inspect slot transaction member");
        }
#endif
        return open_existing(key);
    }
    std::size_t replacement_journal_limit(const ResourceLimits& limits) const {
        const auto values = std::min(limits.max_total_bytes, maximum_group_replacements * limits.max_file_bytes);
        return std::min(limits.max_total_bytes, marker_limit() * 2 + values + 8192);
    }
    void retire_metadata(const std::string& key, Native& file) {
        if (!file) return;
        verify_path(key, *file); unlink(key, *file); file.reset();
    }
    void staged_value(Native& stage, std::string_view bytes, const CommitObserver& observer) {
        observe(observer, CommitPoint::before_data_write);
        stage = create(std::string(slot_data_stage));
        if (observer) {
            // The fault injector sees real native bytes at the interrupted
            // boundary. Ordinary commits write and flush each member once.
            write_native(*stage, bytes.substr(0, bytes.size() / 2));
            observe(observer, CommitPoint::during_data_write);
        }
        write_native(*stage, bytes);
        observe(observer, CommitPoint::after_data_write);
    }
    void publish_slot_data(const std::string& key, Native& stage, Native& destination,
        const CommitObserver& observer) {
        observe(observer, CommitPoint::before_data_publish);
        bool published = false;
        try { rename(std::string(slot_data_stage), key, *stage, destination.get(), &published); }
        catch (...) {
            if (published) destination = std::move(stage);
            throw;
        }
        destination = std::move(stage);
        observe(observer, CommitPoint::after_data_publish);
    }
    void publish_slot_manifest(std::string bytes, std::set<std::string> membership,
        const CommitObserver& observer) {
        observe(observer, CommitPoint::before_manifest_publish);
        auto stage = create(std::string(slot_owner_stage));
        if (observer) {
            write_native(*stage, std::string_view(bytes).substr(0, bytes.size() / 2));
            observe(observer, CommitPoint::during_manifest_write);
        }
        write_native(*stage, bytes);
        bool published = false;
        try { rename(std::string(slot_owner_stage), std::string(marker_name), *stage, marker.get(), &published); }
        catch (...) {
            if (published) { marker = std::move(stage); marker_bytes.swap(bytes); owned_files.swap(membership); }
            throw;
        }
        marker = std::move(stage); marker_bytes.swap(bytes); owned_files.swap(membership);
        observe(observer, CommitPoint::after_manifest_publish);
    }
    struct ReplacementTarget {
        const Replacement* value;
        Native* destination;
        std::optional<std::string_view> prior;
    };
    void commit_replacements(const std::vector<ReplacementTarget>& files, std::size_t old_total,
        const ResourceLimits& limits, const ReplacementObserver& observer, bool& recovery_required) {
        verify_marker();
        if (optional_file(std::string(slot_journal_name)) || optional_file(std::string(slot_journal_stage))
            || optional_file(std::string(slot_data_stage)) || optional_file(std::string(slot_owner_stage)))
            throw std::logic_error("isolated transaction metadata already exists; reopen required");
        ManifestContents projected;
        for (const auto& directory : directories) projected.directories.insert(directory.first);
        projected.files = owned_files;
        std::size_t largest = 0, desired_bytes = 0;
        for (const auto& file : files) {
            const auto& key = file.value->path;
            projected.files.insert(key);
            for (auto slash = key.find('/'); slash != key.npos; slash = key.find('/', slash + 1))
                projected.directories.insert(key.substr(0, slash));
            largest = std::max(largest, file.value->bytes.size());
            desired_bytes = bounded_add(desired_bytes, file.value->bytes.size(), limits.max_total_bytes);
        }
        for (const auto& key : projected.files)
            if (projected.directories.count(key)) throw std::invalid_argument("isolated file transaction conflicts with a directory");
        if (projected.directories.size() > maximum_directories)
            throw std::length_error("isolated file transaction directory count exceeds budget");
        auto next_manifest = manifest_bytes(projected);
        auto membership = projected.files;
        projected.files = owned_files;
        auto old_manifest = manifest_bytes(projected);
        auto journal_size = group_journal_header.size() + 4 + 4 + 4 + 40;
        journal_size = bounded_add(journal_size, old_manifest.size(), replacement_journal_limit(limits));
        journal_size = bounded_add(journal_size, next_manifest.size(), replacement_journal_limit(limits));
        for (const auto& file : files)
            journal_size = bounded_add(journal_size, 4 + file.value->path.size() + 1 + 8 + 40 + 8, replacement_journal_limit(limits));
        journal_size = bounded_add(journal_size, desired_bytes, replacement_journal_limit(limits));
        auto peak = bounded_add(old_total, desired_bytes, limits.max_total_bytes);
        peak = bounded_add(peak, journal_size, limits.max_total_bytes);
        peak = bounded_add(peak, largest, limits.max_total_bytes);
        peak = bounded_add(peak, old_manifest.size(), limits.max_total_bytes);
        (void)bounded_add(peak, next_manifest.size(), limits.max_total_bytes);
        std::string journal_bytes;
        journal_bytes.reserve(journal_size);
        journal_bytes.append(group_journal_header);
        append_key(journal_bytes, old_manifest);
        append_key(journal_bytes, next_manifest);
        append_u32(journal_bytes, files.size());
        for (const auto& file : files) {
            append_key(journal_bytes, file.value->path);
            journal_bytes.push_back(file.prior ? '\1' : '\0');
            append_u64(journal_bytes, file.prior ? file.prior->size() : 0);
            journal_bytes.append(bytes_sha1(file.prior.value_or(std::string_view{})));
            append_u64(journal_bytes, file.value->bytes.size());
            journal_bytes.append(file.value->bytes);
        }
        journal_bytes.append(bytes_sha1(journal_bytes));

        // Parent creation may leave empty owned directories. File membership
        // starts only at the journal decision, as in a single-slot commit.
        for (const auto& file : files) (void)parent(file.value->path);
        if (marker_bytes != old_manifest) throw std::logic_error("isolated transaction parent manifest changed");
        for (const auto& file : files) {
            const auto& key = file.value->path;
            if (*file.destination) {
                verify_path(key, **file.destination);
                if (!file.prior || !matches_bytes(**file.destination, *file.prior))
                    throw std::logic_error("isolated transaction prior native bytes differ");
            } else if (optional_file(key)) throw std::logic_error("isolated transaction destination is not owned");
        }
        Native stage, journal;
        bool decided = false;
        try {
            stage = create(std::string(slot_journal_stage));
            write_native(*stage, journal_bytes);
            if (observer) observer(CommitPoint::before_journal_publish, {});
            rename(std::string(slot_journal_stage), std::string(slot_journal_name), *stage, nullptr, &decided);
            journal = std::move(stage);
            if (observer) observer(CommitPoint::after_journal_publish, {});
            for (const auto& file : files) {
                const auto& key = file.value->path;
                const CommitObserver file_observer = observer ? CommitObserver{[&](CommitPoint point) {
                    observer(point, key);
                }} : CommitObserver{};
                staged_value(stage, file.value->bytes, file_observer);
                publish_slot_data(key, stage, *file.destination, file_observer);
            }
            if (next_manifest != marker_bytes) {
                const CommitObserver manifest_observer = observer ? CommitObserver{[&](CommitPoint point) {
                    observer(point, {});
                }} : CommitObserver{};
                publish_slot_manifest(std::move(next_manifest), std::move(membership), manifest_observer);
            }
            if (observer) observer(CommitPoint::before_journal_retire, {});
            retire_metadata(std::string(slot_journal_name), journal);
        } catch (...) {
            if (decided) { recovery_required = true; throw; }
            const auto failure = std::current_exception();
            try { retire_metadata(std::string(slot_journal_stage), stage); }
            catch (...) { recovery_required = true; throw; }
            std::rethrow_exception(failure);
        }
    }
    void recover_replacements(std::string_view encoded, Native& journal, Native& data_stage,
        Native& owner_stage, const ResourceLimits& limits) {
        const auto record = replacement_journal_view(encoded, marker_limit(), limits);
        if (marker_bytes != record.old_manifest && marker_bytes != record.new_manifest)
            throw std::invalid_argument("isolated transaction owner manifest differs from both generations");
        std::set<std::string> keys;
        for (const auto& file : record.files) keys.insert(file.key);
        validate_members(keys, true);
        const auto check_prefix = [](std::string_view current, std::string_view expected) {
            return current.size() <= expected.size() && current == expected.substr(0, current.size());
        };
        if (owner_stage && !check_prefix(read_bytes(*owner_stage, marker_limit()), record.new_manifest))
            throw std::invalid_argument("isolated transaction owner stage differs from recorded prefix");

        std::vector<Native> targets;
        std::vector<bool> complete;
        std::size_t prior_total = 0, desired_bytes = 0, largest = 0;
        for (const auto& key : owned_files) if (!keys.count(key)) {
            const auto size = extent(*open_existing(key));
            if (size > limits.max_file_bytes) throw std::length_error("isolated transaction member exceeds per-file budget");
            prior_total = bounded_add(prior_total, static_cast<std::size_t>(size), limits.max_total_bytes);
        }
        for (const auto& file : record.files) {
            auto target = optional_file(file.key);
            bool already_published = false;
            if (target) {
                const auto current = read_bytes(*target, limits.max_file_bytes);
                already_published = current == file.bytes;
                if (!already_published && (!file.prior_exists || current.size() != file.prior_size
                    || bytes_sha1(current) != file.prior_sha1))
                    throw std::invalid_argument("isolated transaction target differs from both recorded values");
            } else if (file.prior_exists || (marker_bytes == record.new_manifest && record.old_manifest != record.new_manifest))
                throw std::invalid_argument("isolated transaction target is missing");
            prior_total = bounded_add(prior_total, file.prior_size, limits.max_total_bytes);
            desired_bytes = bounded_add(desired_bytes, file.bytes.size(), limits.max_total_bytes);
            largest = std::max(largest, file.bytes.size());
            targets.push_back(std::move(target));
            complete.push_back(already_published);
        }
        auto peak = bounded_add(prior_total, desired_bytes, limits.max_total_bytes);
        peak = bounded_add(peak, encoded.size(), limits.max_total_bytes);
        peak = bounded_add(peak, largest, limits.max_total_bytes);
        peak = bounded_add(peak, record.old_manifest.size(), limits.max_total_bytes);
        (void)bounded_add(peak, record.new_manifest.size(), limits.max_total_bytes);
        if (data_stage) {
            const auto staged = read_bytes(*data_stage, limits.max_file_bytes);
            if (std::none_of(record.files.begin(), record.files.end(),
                    [&](const auto& file) { return check_prefix(staged, file.bytes); }))
                throw std::invalid_argument("isolated transaction data stage differs from recorded prefix");
        }
        retire_metadata(std::string(slot_owner_stage), owner_stage);
        retire_metadata(std::string(slot_data_stage), data_stage);
        for (std::size_t index = 0; index < record.files.size(); ++index) if (!complete[index]) {
            const auto& file = record.files[index];
            staged_value(data_stage, file.bytes, {});
            publish_slot_data(file.key, data_stage, targets[index], {});
        }
        if (marker_bytes != record.new_manifest) {
            auto membership = manifest_contents(record.new_manifest, limits.max_files);
            publish_slot_manifest(std::string(record.new_manifest), std::move(membership.files), {});
        }
        retire_metadata(std::string(slot_journal_name), journal);
        verify_marker();
    }
    void recover_slot(const ResourceLimits& limits) {
        auto journal = optional_file(std::string(slot_journal_name));
        auto journal_stage = optional_file(std::string(slot_journal_stage));
        auto data_stage = optional_file(std::string(slot_data_stage));
        auto owner_stage = optional_file(std::string(slot_owner_stage));
        if (!journal) {
            if (owner_stage) throw std::invalid_argument("slot owner stage has no committed journal");
            if (!journal_stage && !data_stage) return;
            // These exact reserved single-link scratch identities are the
            // slot protocol's uncommitted members. A valid owner manifest and
            // complete ordinary namespace must precede their removal. Unknown
            // .selenis-isolated-tmp-* members still refuse ordinary reopen.
            if (journal_stage && extent(*journal_stage) > replacement_journal_limit(limits))
                throw std::length_error("uncommitted slot journal stage exceeds byte budget");
            if (data_stage && extent(*data_stage) > limits.max_file_bytes)
                throw std::length_error("uncommitted slot data stage exceeds byte budget");
            validate_members({}, true);
            // Validate the complete ordinary extents and scratch payload peak
            // before deleting even uncommitted protocol metadata on reopen.
            std::size_t peak = marker_bytes.size();
            for (const auto& key : owned_files) {
                auto file = open_existing(key);
                const auto size = extent(*file);
                if (size > limits.max_file_bytes)
                    throw std::length_error("uncommitted slot owner member exceeds per-file budget");
                peak = bounded_add(peak, static_cast<std::size_t>(size), limits.max_total_bytes);
            }
            if (data_stage) peak = bounded_add(peak, static_cast<std::size_t>(extent(*data_stage)), limits.max_total_bytes);
            if (journal_stage) (void)bounded_add(peak, static_cast<std::size_t>(extent(*journal_stage)), limits.max_total_bytes);
            retire_metadata(std::string(slot_journal_stage), journal_stage);
            retire_metadata(std::string(slot_data_stage), data_stage);
            return;
        }
        if (journal_stage) throw std::invalid_argument("committed slot journal has an unrelated journal stage");
        const auto encoded = read_bytes(*journal, replacement_journal_limit(limits));
        recover_replacements(encoded, journal, data_stage, owner_stage, limits);
    }
};
}

struct IsolatedFileStore::Impl {
    struct Entry {
        Impl* owner;
        std::string key;
        std::string bytes;
        Native native;
        bool named = true;
        bool accounted = false;
        bool dirty = true;
        std::size_t handles = 0;
        ~Entry() {
            if (accounted) { owner->total -= bytes.size(); --owner->entry_count; }
        }
    };
    ResourceLimits budget;
    std::thread::id thread = std::this_thread::get_id();
    std::size_t total = 0, handles = 0, entry_count = 0;
    bool slot_busy = false, slot_recovery_required = false;
    std::unique_ptr<DirectoryBackend> directory;
    std::map<std::string, std::shared_ptr<Entry>> entries;

    explicit Impl(ResourceLimits limits) : budget(limits) { validate_limits(limits); }
    void check_thread() const {
        if (thread != std::this_thread::get_id()) throw std::logic_error("isolated store belongs to its construction thread");
        if (slot_recovery_required) throw std::logic_error("isolated slot decision requires owner release and explicit reopen");
        if (slot_busy) throw std::logic_error("isolated slot commit does not allow reentrant access");
    }
    void size_check(std::size_t old_size, std::size_t new_size, std::size_t total_limit) const {
        if (new_size > budget.max_file_bytes) throw std::length_error("isolated per-file byte budget exceeded");
        const auto limit = std::min(budget.max_total_bytes, total_limit);
        if (total - old_size > limit || new_size > limit - (total - old_size))
            throw std::length_error("isolated aggregate byte budget exceeded");
    }
};
struct IsolatedFileStore::File::State {
    std::shared_ptr<Impl> owner;
    std::shared_ptr<Impl::Entry> entry;
    std::size_t cursor = 0;
    bool read = false, write = false, append = false, counted = false;
    ~State() { if (counted) { --owner->handles; --entry->handles; } }
    void check() const {
        if (!counted) throw std::logic_error("isolated file is closed");
        owner->check_thread();
    }
};
IsolatedFileStore::File::File(std::unique_ptr<State> state) : state_(std::move(state)) {}
IsolatedFileStore::File::~File() = default;
bool IsolatedFileStore::File::readable() const { state_->check(); return state_->read; }
bool IsolatedFileStore::File::writable() const { state_->check(); return state_->write; }
std::string_view IsolatedFileStore::File::bytes() const {
    state_->check();
    if (!state_->read) throw std::logic_error("isolated file is not readable");
    return state_->entry->bytes;
}
std::size_t IsolatedFileStore::File::position() const { state_->check(); return state_->cursor; }
std::size_t IsolatedFileStore::File::seek(Origin origin, std::int64_t offset) {
    state_->check();
    std::size_t base = 0;
    switch (origin) {
    case Origin::set: break;
    case Origin::current: base = state_->cursor; break;
    case Origin::end: base = state_->entry->bytes.size(); break;
    default: throw std::invalid_argument("invalid isolated seek origin");
    }
    const auto limit = state_->owner->budget.max_file_bytes;
    if (offset < -static_cast<std::int64_t>(base)
        || offset > static_cast<std::int64_t>(limit - base))
        throw std::invalid_argument("isolated seek exceeds file bounds");
    state_->cursor = static_cast<std::size_t>(static_cast<std::int64_t>(base) + offset);
    return state_->cursor;
}
void IsolatedFileStore::File::write(std::string_view bytes, std::size_t total_limit) {
    state_->check();
    if (!state_->write) throw std::logic_error("isolated file is not writable");
    auto& entry = *state_->entry;
    const auto begin = state_->append ? entry.bytes.size() : state_->cursor;
    if (bytes.size() > state_->owner->budget.max_file_bytes - begin)
        throw std::length_error("isolated write exceeds per-file bounds");
    const auto end = begin + bytes.size();
    const auto size = bytes.empty() ? entry.bytes.size() : std::max(entry.bytes.size(), end);
    state_->owner->size_check(entry.bytes.size(), size, total_limit);
    // Stage even overlapping input views; failures leave bytes and cursor intact.
    auto staged = entry.bytes;
    staged.resize(size, '\0');
    if (!bytes.empty()) staged.replace(begin, bytes.size(), bytes.data(), bytes.size());
    state_->owner->total = state_->owner->total - entry.bytes.size() + staged.size();
    entry.bytes.swap(staged);
    if (!bytes.empty()) entry.dirty = true;
    state_->cursor = end;
}
void IsolatedFileStore::File::flush() {
    state_->check();
    auto& entry = *state_->entry;
    // Named directory entries publish bytes; unlinked views retain only buffers.
    if (state_->owner->directory && entry.dirty)
        state_->owner->directory->flush_owned(entry.key, entry.native, entry.bytes, entry.named);
    entry.dirty = false;
}
void IsolatedFileStore::File::close() {
    state_->check();
    if (state_->write) flush();
    --state_->owner->handles;
    --state_->entry->handles;
    state_->counted = false;
    state_->entry.reset();
    state_->owner.reset();
}
IsolatedFileStore::IsolatedFileStore(ResourceLimits limits) : impl_(std::make_shared<Impl>(limits)) {}
IsolatedFileStore::~IsolatedFileStore() = default;
std::shared_ptr<IsolatedFileStore> IsolatedFileStore::create_directory(
    const std::filesystem::path& root, ResourceLimits limits) {
    auto store = std::make_shared<IsolatedFileStore>(limits);
    store->impl_->directory = std::make_unique<DirectoryBackend>(root, limits.max_files);
    return store;
}
std::shared_ptr<IsolatedFileStore> IsolatedFileStore::reopen_existing(
    const std::filesystem::path& root, ResourceLimits limits) {
    return open_directory(root,limits,{});
}
std::shared_ptr<IsolatedFileStore> IsolatedFileStore::open_native_saves(
    const std::filesystem::path& root, std::string save_directory, ResourceLimits limits) {
    if (!save_directory.empty() && key(save_directory) != save_directory)
        throw std::invalid_argument("native save subdirectory must be canonical");
    return open_directory(root,limits,std::move(save_directory));
}
std::shared_ptr<IsolatedFileStore> IsolatedFileStore::open_directory(
    const std::filesystem::path& root, ResourceLimits limits, std::optional<std::string> native_saves) {
    auto store = std::make_shared<IsolatedFileStore>(limits);
    auto& owner = *store->impl_;
    const bool create = native_saves && !std::filesystem::exists(std::filesystem::symlink_status(root));
    owner.directory = std::make_unique<DirectoryBackend>(root, limits.max_files, create, std::move(native_saves));
    owner.directory->load_manifest(limits);
    for (const auto& key : owner.directory->owned_files) {
        auto entry = std::make_shared<Impl::Entry>();
        entry->owner = &owner; entry->key = key;
        entry->native = owner.directory->open_existing(key);
        const auto size = owner.directory->extent(*entry->native);
        if (size > limits.max_file_bytes) throw std::length_error("existing isolated file exceeds per-file budget");
        owner.size_check(0, static_cast<std::size_t>(size), limits.max_total_bytes);
        entry->bytes = owner.directory->read_bytes(*entry->native, limits.max_file_bytes);
        owner.directory->verify_path(key, *entry->native);
        owner.entries.emplace(key, entry);
        entry->dirty = false; entry->accounted = true;
        owner.total += entry->bytes.size(); ++owner.entry_count;
    }
    owner.directory->validate_members();
    return store;
}
std::string IsolatedFileStore::key(std::string_view path) {
    auto normalized = resource_key(path);
    std::size_t begin = 0, depth = 0;
    while (begin < normalized.size()) {
        const auto slash = normalized.find('/', begin);
        const auto length = (slash == normalized.npos ? normalized.size() : slash) - begin;
        const auto part = std::string_view(normalized).substr(begin, length);
        const auto reserved_metadata = part.size() >= metadata_prefix.size()
            && std::equal(metadata_prefix.begin(), metadata_prefix.end(), part.begin(), [](char expected, char actual) {
                if (actual >= 'A' && actual <= 'Z') actual = static_cast<char>(actual - 'A' + 'a');
                return expected == actual;
            });
        if (reserved_metadata)
            throw std::invalid_argument("isolated key is reserved for owner metadata");
        if (++depth > 32 || part.size() > 240 || part.back() == '.' || part.back() == ' '
            || part.find_first_of("<>\"|?*") != part.npos)
            throw std::invalid_argument("isolated key is not a portable relative file name");
        std::string base(part.substr(0, part.find('.')));
        while (!base.empty() && (base.back() == ' ' || base.back() == '.')) base.pop_back();
        for (auto& ch : base) if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
        if (base == "CON" || base == "PRN" || base == "AUX" || base == "NUL"
            || base == "CONIN$" || base == "CONOUT$" || base == "CLOCK$"
            || (base.size() == 4 && (base.compare(0, 3, "COM") == 0 || base.compare(0, 3, "LPT") == 0)
                && base[3] >= '0' && base[3] <= '9')
            || ((base.compare(0, 3, "COM") == 0 || base.compare(0, 3, "LPT") == 0)
                && (base.substr(3) == "\xc2\xb9" || base.substr(3) == "\xc2\xb2" || base.substr(3) == "\xc2\xb3")))
            throw std::invalid_argument("isolated key names a reserved device");
        if (slash == normalized.npos) break;
        begin = slash + 1;
    }
    return normalized;
}
std::unique_ptr<IsolatedFileStore::File> IsolatedFileStore::open(
    std::string_view input, Mode mode, std::optional<std::string> initial, std::size_t total_limit) {
    impl_->check_thread();
    const auto path = mode == Mode::read ? resource_key(input) : key(input);
    bool readable = false, writable = false, truncate = false, append = false, must_exist = false;
    switch (mode) {
    case Mode::read: readable = true; must_exist = true; break;
    case Mode::write: writable = true; truncate = true; break;
    case Mode::append: writable = true; append = true; break;
    case Mode::read_update: readable = writable = must_exist = true; break;
    case Mode::write_update: readable = writable = truncate = true; break;
    case Mode::append_update: readable = writable = append = true; break;
    default: throw std::invalid_argument("invalid isolated open mode");
    }
    if (impl_->handles >= impl_->budget.max_files) throw std::length_error("isolated handle count budget exceeded");
    auto found = impl_->entries.find(path);
    if (found == impl_->entries.end() && must_exist && (!initial || mode == Mode::read)) return nullptr;
    const bool creating = found == impl_->entries.end();
    if (creating && impl_->entry_count >= impl_->budget.max_files)
        throw std::length_error("isolated stored-file count budget exceeded");
    auto entry = creating ? std::make_shared<Impl::Entry>() : found->second;
    if (creating) {
        entry->owner = impl_.get(); entry->key = path;
        if (!truncate && initial) entry->bytes = std::move(*initial);
        impl_->size_check(0, entry->bytes.size(), total_limit);
    } else impl_->size_check(entry->bytes.size(), truncate ? 0 : entry->bytes.size(), total_limit);
    auto state = std::make_unique<File::State>();
    state->owner = impl_; state->entry = entry;
    state->read = readable; state->write = writable; state->append = append;
    // Append-update starts at the beginning; every write still targets live EOF.
    state->cursor = append && !readable ? entry->bytes.size() : 0;
    std::unique_ptr<File> file(new File(std::move(state)));
    if (writable && impl_->directory) impl_->directory->verify_marker();
    if (creating) {
        auto registration = impl_->entries.emplace(path, entry).first;
        try {
            if (impl_->directory) {
                entry->native = impl_->directory->create(path);
                impl_->directory->register_file(path);
            }
        } catch (...) {
            const auto failure = std::current_exception();
            impl_->entries.erase(registration);
            if (entry->native) impl_->directory->unlink(path, *entry->native);
            std::rethrow_exception(failure);
        }
        entry->accounted = true; ++impl_->entry_count; impl_->total += entry->bytes.size();
    } else if (truncate) {
        impl_->total -= entry->bytes.size();
        entry->bytes.clear(); entry->dirty = true;
    }
    ++impl_->handles;
    ++entry->handles;
    file->state_->counted = true;
    return file;
}
std::optional<std::string> IsolatedFileStore::read(std::string_view path) const {
    return read_bounded(path, impl_->budget.max_file_bytes);
}
std::unique_ptr<ResourceStream> IsolatedFileStore::open(std::string_view path, ResourceStreamLimits limits) const {
    detail::validate_stream_limits(limits);
    const auto maximum = static_cast<std::size_t>(std::min<std::uint64_t>(
        limits.max_file_bytes, limits.max_buffer_bytes));
    auto bytes = read_bounded(path, maximum);
    if (!bytes) return {};
    const auto length = bytes->size();
    return std::make_unique<detail::MemoryResourceStream>(
        std::make_shared<const std::string>(std::move(*bytes)), 0, length, limits);
}
std::optional<std::string> IsolatedFileStore::read_bounded(std::string_view path, std::size_t max_bytes) const {
    impl_->check_thread();
    const auto found = impl_->entries.find(resource_key(path));
    if (found == impl_->entries.end()) return std::nullopt;
    if (found->second->bytes.size() > max_bytes)
        throw std::length_error("isolated read exceeds the caller's byte budget");
    return found->second->bytes;
}
std::optional<std::string> IsolatedFileStore::read_prefix(std::string_view path, std::size_t max_bytes) const {
    impl_->check_thread();
    const auto found = impl_->entries.find(resource_key(path));
    if (found == impl_->entries.end()) return std::nullopt;
    return found->second->bytes.substr(0, max_bytes);
}
std::optional<std::size_t> IsolatedFileStore::file_size(std::string_view path) const {
    impl_->check_thread();
    const auto found = impl_->entries.find(resource_key(path));
    if (found == impl_->entries.end()) return std::nullopt;
    return found->second->bytes.size();
}
bool IsolatedFileStore::contains(std::string_view path) const {
    impl_->check_thread(); return impl_->entries.count(resource_key(path)) != 0;
}
std::optional<std::int64_t> IsolatedFileStore::modified_time_unix_seconds(std::string_view path) const {
    impl_->check_thread();
    const auto found = impl_->entries.find(resource_key(path));
    if (found == impl_->entries.end() || !impl_->directory) return {};
    impl_->directory->verify_path(found->first, *found->second->native);
    return impl_->directory->modified_time_unix_seconds(*found->second->native);
}
bool IsolatedFileStore::remove(std::string_view path) {
    impl_->check_thread();
    const auto found = impl_->entries.find(key(path));
    if (found == impl_->entries.end()) return false;
    if (impl_->directory) impl_->directory->remove_owned(found->first, *found->second->native);
    found->second->named = false;
    impl_->entries.erase(found);
    return true;
}
void IsolatedFileStore::replace(std::string_view input, std::string bytes, std::size_t total_limit) {
    impl_->check_thread();
    const auto path = key(input);
    const auto found = impl_->entries.find(path);
    if (found != impl_->entries.end()) {
        auto& entry = *found->second;
        impl_->size_check(entry.bytes.size(), bytes.size(), total_limit);
        bool published = false;
        try {
            if (impl_->directory)
                impl_->directory->atomic_replace(path, entry.native, bytes, &published);
        } catch (...) {
            // The native rename may have succeeded before its final identity
            // check failed. Reflect the complete published value in that case.
            if (published) {
                impl_->total = impl_->total - entry.bytes.size() + bytes.size();
                entry.bytes.swap(bytes);
                entry.dirty = false;
            }
            throw;
        }
        impl_->total = impl_->total - entry.bytes.size() + bytes.size();
        entry.bytes.swap(bytes);
        entry.dirty = false;
        return;
    }
    if (impl_->entry_count >= impl_->budget.max_files)
        throw std::length_error("isolated stored-file count budget exceeded");
    impl_->size_check(0, bytes.size(), total_limit);
    auto entry = std::make_shared<Impl::Entry>();
    entry->owner = impl_.get();
    entry->key = path;
    entry->bytes = std::move(bytes);
    auto registration = impl_->entries.emplace(path, entry).first;
    bool registered = false, published = false;
    try {
        if (impl_->directory) {
            entry->native = impl_->directory->create(path);
            impl_->directory->register_file(path);
            registered = true;
            impl_->directory->atomic_replace(path, entry->native, entry->bytes, &published);
        }
    } catch (...) {
        if (published) {
            entry->accounted = true;
            entry->dirty = false;
            ++impl_->entry_count;
            impl_->total += entry->bytes.size();
        } else {
            const auto failure = std::current_exception();
            impl_->entries.erase(registration);
            if (entry->native) {
                if (registered) impl_->directory->remove_owned(path, *entry->native);
                else impl_->directory->unlink(path, *entry->native);
            }
            std::rethrow_exception(failure);
        }
        throw;
    }
    entry->accounted = true;
    entry->dirty = false;
    ++impl_->entry_count;
    impl_->total += entry->bytes.size();
}
void IsolatedFileStore::replace_group(std::vector<Replacement> replacements, const ReplacementObserver& observer) {
    impl_->check_thread();
    if (replacements.empty() || replacements.size() > maximum_group_replacements)
        throw std::invalid_argument("isolated file transaction requires one to five replacements");
    const auto& limits = impl_->budget;
    auto total = impl_->total;
    std::size_t new_files = 0, desired = 0;
    std::set<std::string> keys;
    std::map<std::string, std::shared_ptr<Impl::Entry>> additions;
    std::vector<std::shared_ptr<Impl::Entry>> entries;
    std::vector<DirectoryBackend::ReplacementTarget> native;
    entries.reserve(replacements.size());
    native.reserve(replacements.size());
    for (auto& value : replacements) {
        value.path = key(value.path);
        if (!keys.insert(value.path).second)
            throw std::invalid_argument("isolated file transaction destination is repeated");
        if (value.bytes.size() > limits.max_file_bytes)
            throw std::length_error("isolated file transaction exceeds per-file byte budget");
        desired = bounded_add(desired, value.bytes.size(), limits.max_total_bytes);
        const auto found = impl_->entries.find(value.path);
        if (found == impl_->entries.end()) {
            if (++new_files > limits.max_files - impl_->entry_count)
                throw std::length_error("isolated file transaction count exceeds budget");
            auto entry = std::make_shared<Impl::Entry>();
            entry->owner = impl_.get();
            entry->key = value.path;
            additions.emplace(value.path, entry);
            entries.push_back(std::move(entry));
            native.push_back({&value, &entries.back()->native, {}});
        } else {
            const auto& entry = found->second;
            if (entry->dirty)
                throw std::logic_error("isolated file transaction requires committed destination bytes");
            total -= entry->bytes.size();
            entries.push_back(entry);
            native.push_back({&value, &entry->native, entry->bytes});
        }
    }
    total = bounded_add(total, desired, limits.max_total_bytes);
    struct Busy {
        Impl& owner;
        explicit Busy(Impl& value) : owner(value) { owner.slot_busy = true; }
        ~Busy() { owner.slot_busy = false; }
    } busy(*impl_);
    if (impl_->directory) {
        bool recovery_required = false;
        try { impl_->directory->commit_replacements(native, impl_->total, limits, observer, recovery_required); }
        catch (...) {
            if (recovery_required) impl_->slot_recovery_required = true;
            throw;
        }
    } else if (observer) {
        observer(CommitPoint::before_data_publish, {});
    }
    impl_->entries.merge(additions);
    for (std::size_t index = 0; index < entries.size(); ++index) {
        auto& entry = *entries[index];
        entry.bytes.swap(replacements[index].bytes);
        entry.accounted = true;
        entry.dirty = false;
    }
    impl_->entry_count += new_files;
    impl_->total = total;
}
bool IsolatedFileStore::rename(std::string_view from, std::string_view to) {
    impl_->check_thread();
    const auto source = key(from), destination = key(to);
    const auto found = impl_->entries.find(source);
    if (found == impl_->entries.end()) return false;
    if (source == destination) return true;
    const auto target = impl_->entries.find(destination);
    if (impl_->directory && target != impl_->entries.end())
        throw std::logic_error("directory rename cannot replace an existing owned file");
    auto staged = impl_->entries; // Allocate namespace changes before touching native state.
    staged.insert_or_assign(destination, found->second);
    staged.erase(source);
    bool published = false;
    try {
        if (impl_->directory) impl_->directory->rename_owned(source, destination, *found->second->native, published);
    } catch (...) {
        if (published) { found->second->key = destination; impl_->entries.swap(staged); }
        throw;
    }
    if (target != impl_->entries.end()) target->second->named = false;
    found->second->key = destination;
    impl_->entries.swap(staged);
    return true;
}
std::size_t IsolatedFileStore::file_count() const { impl_->check_thread(); return impl_->entries.size(); }
std::size_t IsolatedFileStore::open_file_count() const { impl_->check_thread(); return impl_->handles; }
std::size_t IsolatedFileStore::owned_bytes() const { impl_->check_thread(); return impl_->total; }
const ResourceLimits& IsolatedFileStore::limits() const { impl_->check_thread(); return impl_->budget; }
bool IsolatedFileStore::directory_backed() const { impl_->check_thread(); return bool(impl_->directory); }
IsolatedFileStore::FlushStats IsolatedFileStore::flush_stats() const noexcept {
    if (!impl_ || !impl_->directory) return {};
    return {impl_->directory->flush_calls, impl_->directory->flush_us};
}
void IsolatedFileStore::reset_flush_stats() noexcept {
    if (impl_ && impl_->directory) {
        impl_->directory->flush_calls = 0;
        impl_->directory->flush_us = 0;
    }
}
}
