// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/packs.hpp"
#include "selenis/resource_file.hpp"
#include "resource_io.hpp"
#include "resource_stream.hpp"
#include "pack_index.hpp"
#include "pf8_payload.hpp"
#include "sha1.hpp"
#include <algorithm>
#include <charconv>
#include <cstring>
#include <limits>
#include <set>
#include <stdexcept>
#include <utility>

namespace selenis {
std::int64_t PackMemberExtent::tell(std::int64_t backing_position) const noexcept {
    if (backing_position < 0 || static_cast<std::uint64_t>(backing_position) < archive_offset)
        return -1;
    const auto relative = static_cast<std::uint64_t>(backing_position) - archive_offset;
    return relative <= size ? static_cast<std::int64_t>(relative) : -1;
}
namespace {
class IndexReader {
public:
    explicit IndexReader(std::string_view bytes) : bytes_(bytes) {}
    std::size_t position() const noexcept { return position_; }
    bool finished() const noexcept { return position_ == bytes_.size(); }
    std::uint32_t u32() {
        const auto bytes = take(4);
        std::uint32_t result = 0;
        for (unsigned i = 0; i < 4; ++i)
            result |= static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[i])) << (8 * i);
        return result;
    }
    std::string_view take(std::size_t size) {
        if (size > bytes_.size() - position_)
            throw std::invalid_argument("truncated pack index");
        const auto result = bytes_.substr(position_, size);
        position_ += size;
        return result;
    }
private:
    std::string_view bytes_;
    std::size_t position_ = 0;
};
void validate_pack_limits(const PackLimits& limits) {
    detail::validate_limits(limits.resources);
    if (!limits.max_archive_bytes || !limits.max_index_bytes)
        throw std::invalid_argument("pack limits must be positive");
}
std::string ascii_member(std::string_view name) {
    for (const unsigned char byte : name)
        if (byte >= 128) throw std::invalid_argument("non-ASCII pack name is unsupported");
    return resource_key(name);
}
std::string folded_ascii(std::string_view key) {
    std::string result(key);
    for (char& byte : result)
        if (byte >= 'A' && byte <= 'Z') byte = static_cast<char>(byte - 'A' + 'a');
    return result;
}
std::array<unsigned char, 20> index_mask(std::string_view index) {
    SHA1 digest;
    digest.update(std::string(index));
    const auto hex = digest.final();
    if (hex.size() != 40) throw std::logic_error("unexpected SHA-1 digest length");
    std::array<unsigned char, 20> result{};
    for (std::size_t i = 0; i < result.size(); ++i) {
        unsigned value = 0;
        const auto* begin = hex.data() + 2 * i;
        const auto conversion = std::from_chars(begin, begin + 2, value, 16);
        if (conversion.ec != std::errc{} || conversion.ptr != begin + 2)
            throw std::logic_error("unexpected SHA-1 digest encoding");
        result[i] = static_cast<unsigned char>(value);
    }
    return result;
}
bool valid_pack_utf8(std::string_view value) noexcept {
    const auto continuation = [](unsigned byte) { return (byte & 0xc0) == 0x80; };
    for (std::size_t pos = 0; pos < value.size();) {
        const auto lead = static_cast<unsigned char>(value[pos++]);
        if (lead < 0x80) continue;

        unsigned remaining;
        if (lead >= 0xc2 && lead <= 0xdf) remaining = 1;
        else if (lead >= 0xe0 && lead <= 0xef) remaining = 2;
        else if (lead >= 0xf0 && lead <= 0xf4) remaining = 3;
        else return false;
        if (value.size() - pos < remaining) return false;

        const auto first = static_cast<unsigned char>(value[pos++]);
        if (!continuation(first)
            || (lead == 0xe0 && first < 0xa0) || (lead == 0xed && first > 0x9f)
            || (lead == 0xf0 && first < 0x90) || (lead == 0xf4 && first > 0x8f))
            return false;
        for (unsigned i = 1; i < remaining; ++i) {
            if (!continuation(static_cast<unsigned char>(value[pos++]))) return false;
        }
    }
    return true;
}
}
namespace detail {
std::string utf8_pack_key(std::string_view path) {
    auto key = resource_key(path);
    if (!valid_pack_utf8(key)) throw std::invalid_argument("pack name requires valid UTF-8");
    return key;
}
PackHeader decode_pack_header(std::string_view header, std::uint64_t archive_bytes,
                              std::size_t max_index_bytes) {
    if (header.size() < 7 || archive_bytes < 7) throw std::invalid_argument("truncated pack header");
    const auto signature = header.substr(0, 3);
    PackFormat format;
    if (signature == "pf8") format = PackFormat::pf8;
    else if (signature == "pf6") format = PackFormat::pf6;
    else throw std::invalid_argument("unsupported pack signature; only pf6/pf8 subset");
    IndexReader reader(header.substr(3, 4));
    const auto size = static_cast<std::size_t>(reader.u32());
    if (size < 20 || size > max_index_bytes || size > archive_bytes - 7)
        throw std::invalid_argument("invalid or unsupported pack index length");
    return {format, size};
}
PackIndex decode_pack_index(PackFormat format, std::string_view index,
                            std::uint64_t archive_bytes, std::size_t max_files,
                            std::uint64_t max_member_bytes, std::uint64_t max_total_bytes,
                            bool utf8_names) {
    if (index.size() < 20 || archive_bytes < 7 || index.size() > archive_bytes - 7)
        throw std::invalid_argument("invalid or unsupported pack index length");
    const auto data_begin = UINT64_C(7) + index.size();
    IndexReader reader(index);
    const auto count = reader.u32();
    if (count > max_files || count > (index.size() - 20) / 25)
        throw std::length_error("pack member count exceeds index or configured limit");
    PackIndex result;
    std::vector<std::uint32_t> metadata_positions;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
    std::set<std::string> folded_names;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto name_size = reader.u32();
        if (!name_size || name_size > 1024)
            throw std::invalid_argument("pack member name length is unsupported");
        const auto name = reader.take(name_size);
        auto key = utf8_names ? utf8_pack_key(name) : ascii_member(name);
        metadata_positions.push_back(static_cast<std::uint32_t>(reader.position()));
        // The selected archive owns every member. Native OpenPackFile consumes
        // this String, then overwrites it with that archive's identity. It is
        // neither a source redirect nor a path to open. Keep the physical field
        // boundary even when its discarded bytes contain NUL or separators.
        const auto storage_size = reader.u32();
        (void)reader.take(storage_size);
        const auto offset = static_cast<std::uint64_t>(reader.u32());
        const auto amount = static_cast<std::uint64_t>(reader.u32());
        if (offset < data_begin || offset > archive_bytes || amount > archive_bytes - offset)
            throw std::invalid_argument("pack member extent is outside payload");
        if (amount > max_member_bytes || amount > max_total_bytes - result.byte_count)
            throw std::length_error("pack member or total byte limit exceeded");
        if (!folded_names.emplace(folded_ascii(key)).second)
            throw std::invalid_argument("duplicate or case-colliding normalized pack member");
        result.files.emplace(std::move(key), PackRecord{offset, amount});
        result.byte_count += amount;
        if (amount) ranges.emplace_back(offset, offset + amount);
    }
    const auto metadata_begin = reader.position();
    if (reader.u32() != static_cast<std::uint64_t>(count) + 1)
        throw std::invalid_argument("unsupported pack serializer metadata count");
    for (const auto position : metadata_positions)
        if (reader.u32() != position || reader.u32() != 0)
            throw std::invalid_argument("unsupported pack serializer field metadata");
    if (reader.u32() != 0 || reader.u32() != 0 || reader.u32() != metadata_begin || !reader.finished())
        throw std::invalid_argument("unsupported pack serializer metadata footer");
    std::sort(ranges.begin(), ranges.end());
    std::uint64_t end = data_begin;
    for (const auto& range : ranges) {
        if (range.first < end) throw std::invalid_argument("overlapping pack members are unsupported");
        end = range.second;
    }
    if (format == PackFormat::pf8) result.mask = index_mask(index);
    return result;
}
}
PackResources::PackResources(std::string archive, PackLimits limits)
    : archive_(std::make_shared<const std::string>(std::move(archive))) {
    validate_pack_limits(limits);
    if (archive_->size() > limits.max_archive_bytes)
        throw std::length_error("pack archive byte limit exceeded");
    const auto header = detail::decode_pack_header(*archive_, archive_->size(), limits.max_index_bytes);
    format_ = header.format;
    const auto index = std::string_view(*archive_).substr(7, header.index_bytes);
    auto decoded = detail::decode_pack_index(format_, index, archive_->size(), limits.resources.max_files,
                                             limits.resources.max_file_bytes, limits.resources.max_total_bytes);
    mask_ = decoded.mask;
    byte_count_ = static_cast<std::size_t>(decoded.byte_count);
    for (auto& file : decoded.files)
        files_.emplace(file.first, Record{static_cast<std::size_t>(file.second.offset),
                                         static_cast<std::size_t>(file.second.amount)});
}
std::optional<std::string> PackResources::read(std::string_view path) const {
    const auto found = files_.find(resource_key(path));
    if (found == files_.end()) return std::nullopt;
    std::string result = archive_->substr(found->second.offset, found->second.amount);
    if (format_ == PackFormat::pf8)
        detail::xor_pf8_payload(result.data(), result.size(), mask_, 0);
    return result;
}
bool PackResources::any_indexed_file(const NamePredicate& matches) const {
    for (const auto& item : files_) if (matches(item.first)) return true;
    return false;
}
bool PackResources::contains(std::string_view path) const {
    return files_.find(resource_key(path)) != files_.end();
}
std::optional<ImmutableResourceIdentity> PackResources::immutable_identity(std::string_view path) const {
    auto key = resource_key(path);
    if (files_.find(key) == files_.end()) return std::nullopt;
    return ImmutableResourceIdentity{archive_, std::move(key)};
}
std::optional<PackMemberExtent> PackResources::member_extent(std::string_view path) const {
    const auto found = files_.find(resource_key(path));
    if (found == files_.end()) return std::nullopt;
    return PackMemberExtent{found->second.offset, found->second.amount};
}
std::unique_ptr<ResourceStream> PackResources::open(std::string_view path, ResourceStreamLimits limits) const {
    detail::validate_stream_limits(limits);
    const auto found = files_.find(resource_key(path));
    if (found == files_.end()) return {};
    const auto mask = format_ == PackFormat::pf8
        ? std::optional<std::array<unsigned char, 20>>(mask_) : std::nullopt;
    return std::make_unique<detail::MemoryResourceStream>(archive_, found->second.offset,
                                                        found->second.amount, limits, mask);
}
std::unique_ptr<ResourceFileSource> PackResources::open_file_source(std::string_view path,
                                                                  ResourceStreamLimits limits) const {
    detail::validate_stream_limits(limits);
    const auto key = ascii_member(path);
    const auto found = files_.find(key);
    if (found == files_.end()) return {};
    const auto record = found->second;
    if (record.amount > limits.max_file_bytes) throw std::length_error("pack member exceeds file byte budget");
    auto source = std::make_unique<ResourceFileSource>();
    source->backing_bytes = archive_->size();
    source->member_offset = record.offset;
    source->member_bytes = record.amount;
    source->pack_member = true;
    source->selected_path = "memory-pack";
    source->max_read_bytes = limits.max_read_bytes;
    if (format_ == PackFormat::pf8) source->mask = mask_;
    source->read_at = [bytes = archive_, budget = source->max_read_bytes](std::uint64_t offset, void* target, std::size_t count) {
        if (count > budget) throw std::length_error("pack backing read exceeds selected request budget");
        if (count && !target) throw std::invalid_argument("pack backing read destination is null");
        if (offset > bytes->size() || count > bytes->size() - offset)
            throw std::out_of_range("pack backing read exceeds immutable archive");
        if (count) std::memcpy(target, bytes->data() + static_cast<std::size_t>(offset), count);
        return count;
    };
    return source;
}
bool PackResources::get_file_list(std::vector<std::string>& output, ResourceLimits limits) const {
    detail::validate_limits(limits);
    if (files_.size() > limits.max_files) throw std::length_error("pack filename count budget exceeded");
    std::size_t bytes = 0;
    for (const auto& item : files_) {
        if (item.first.size() > limits.max_file_bytes || item.first.size() > limits.max_total_bytes - bytes)
            throw std::length_error("pack filename byte budget exceeded");
        bytes += item.first.size();
    }
    std::vector<std::string> candidate;
    candidate.reserve(files_.size());
    for (const auto& item : files_) candidate.push_back(item.first);
    output.swap(candidate);
    return true;
}
std::shared_ptr<const PackResources> snapshot_pack(const std::filesystem::path& path, PackLimits limits) {
    validate_pack_limits(limits);
    const auto status = std::filesystem::symlink_status(path);
    if (std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status))
        throw std::invalid_argument("explicit pack must be a regular non-symlink file");
    const auto resolved = std::filesystem::canonical(path);
    if (std::filesystem::file_size(resolved) > limits.max_archive_bytes)
        throw std::length_error("pack archive byte limit exceeded");
    return std::make_shared<PackResources>(detail::read_snapshot_file(resolved, limits.max_archive_bytes), limits);
}
}
