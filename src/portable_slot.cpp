// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/portable_slot.hpp"
#include "sha1.hpp"
#include <algorithm>
#include <limits>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>

namespace selenis {
namespace {
constexpr std::string_view magic("SELSLOT\0", 8);
constexpr std::size_t header_bytes = 184, domain_entry_bytes = 32;
constexpr std::size_t object_entry_bytes = 12, reference_entry_bytes = 24;
constexpr std::size_t digest_offset = 160;
constexpr std::uint32_t checksum_sha1 = 1, checksum_version = 1;
constexpr SlotObject container_root{0, 1};

bool equal(SlotObject a, SlotObject b) noexcept { return a.domain == b.domain && a.id == b.id; }
bool less(SlotObject a, SlotObject b) noexcept {
    return std::tie(a.domain, a.id) < std::tie(b.domain, b.id);
}
bool equal(SlotReference a, SlotReference b) noexcept { return equal(a.from, b.from) && equal(a.to, b.to); }
bool less(SlotReference a, SlotReference b) noexcept {
    return less(a.from, b.from) || (equal(a.from, b.from) && less(a.to, b.to));
}
bool zero(const SlotDigest& digest) noexcept {
    return std::all_of(digest.begin(), digest.end(), [](unsigned char value) { return value == 0; });
}
bool equal(const SlotCompatibility& a, const SlotCompatibility& b) noexcept {
    return a.resource_identity_version == b.resource_identity_version
        && a.resource_collection_sha1 == b.resource_collection_sha1
        && a.parser_id == b.parser_id && a.parser_version == b.parser_version
        && a.encoding_id == b.encoding_id && a.encoding_version == b.encoding_version
        && a.parser_configuration_sha1 == b.parser_configuration_sha1;
}
void compatibility(const SlotCompatibility& value) {
    if (!value.resource_identity_version || zero(value.resource_collection_sha1)
        || !value.parser_id || !value.parser_version || !value.encoding_id || !value.encoding_version
        || zero(value.parser_configuration_sha1))
        throw std::invalid_argument("slot requires explicit collection, parser and encoding identities");
}
SlotLimits limits_checked(SlotLimits limits) {
    if (limits.container_bytes < header_bytes || limits.container_bytes > SlotLimits::maximum_container_bytes
        || !limits.domain_bytes || limits.domain_bytes > SlotLimits::maximum_domain_bytes
        || !limits.domains || limits.domains > SlotLimits::maximum_domains
        || limits.objects > SlotLimits::maximum_objects || limits.references > SlotLimits::maximum_references
        || limits.display_bytes < 16 || limits.display_bytes > 64 * 1024
        || !limits.display_string_bytes || limits.display_string_bytes > limits.display_bytes
        || !limits.slot_name_bytes || limits.slot_name_bytes > 1024)
        throw std::invalid_argument("invalid portable slot limits");
    return limits;
}
std::size_t add(std::size_t a, std::size_t b, std::size_t limit) {
    if (a > limit || b > limit - a) throw std::length_error("slot byte budget exceeded");
    return a + b;
}
std::size_t multiply(std::size_t count, std::size_t width, std::size_t limit) {
    if (count > limit / width) throw std::length_error("slot table byte budget exceeded");
    return count * width;
}
void valid_utf8(std::string_view text) {
    std::size_t cursor = 0;
    while (cursor < text.size()) {
        const auto lead = static_cast<unsigned char>(text[cursor++]);
        if (!lead) throw std::invalid_argument("slot display/name contains NUL");
        if (lead < 0x80) continue;
        unsigned remaining = 0;
        std::uint32_t value = 0, minimum = 0;
        if (lead >= 0xc2 && lead <= 0xdf) { remaining = 1; value = lead & 0x1f; minimum = 0x80; }
        else if (lead >= 0xe0 && lead <= 0xef) { remaining = 2; value = lead & 0x0f; minimum = 0x800; }
        else if (lead >= 0xf0 && lead <= 0xf4) { remaining = 3; value = lead & 0x07; minimum = 0x10000; }
        else throw std::invalid_argument("invalid slot UTF-8 lead byte");
        if (remaining > text.size() - cursor) throw std::invalid_argument("truncated slot UTF-8");
        for (unsigned i = 0; i < remaining; ++i) {
            const auto byte = static_cast<unsigned char>(text[cursor++]);
            if ((byte & 0xc0) != 0x80) throw std::invalid_argument("invalid slot UTF-8 continuation");
            value = (value << 6) | (byte & 0x3f);
        }
        if (value < minimum || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))
            throw std::invalid_argument("invalid slot UTF-8 scalar");
    }
}
std::uint64_t word(std::string_view bytes, std::size_t offset, unsigned width) {
    if (offset > bytes.size() || width > bytes.size() - offset)
        throw std::invalid_argument("truncated slot integer");
    std::uint64_t value = 0;
    for (unsigned i = 0; i < width; ++i)
        value |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[offset + i])) << (8 * i);
    return value;
}
void append(std::string& bytes, std::uint64_t value, unsigned width) {
    for (unsigned i = 0; i < width; ++i) bytes.push_back(static_cast<char>(value >> (8 * i)));
}
void append(std::string& bytes, const SlotDigest& value) {
    bytes.append(reinterpret_cast<const char*>(value.data()), value.size());
}
SlotDigest digest_at(std::string_view bytes, std::size_t offset) {
    if (offset > bytes.size() || SlotDigest{}.size() > bytes.size() - offset)
        throw std::invalid_argument("truncated slot digest");
    SlotDigest result{};
    std::copy_n(bytes.begin() + static_cast<std::ptrdiff_t>(offset), result.size(), result.begin());
    return result;
}
SlotDigest integrity(std::string_view bytes) {
    uint32_t digest[5];
    std::string buffer;
    uint64_t transforms = 0;
    reset(digest, buffer, transforms);
    const auto feed = [&](std::string_view value) {
        if (!buffer.empty() && buffer.size() + value.size() >= BLOCK_BYTES) {
            const auto fill = BLOCK_BYTES - buffer.size();
            buffer.append(value.data(), fill);
            uint32_t block[BLOCK_INTS];
            buffer_to_block(buffer, block);
            transform(digest, block, transforms);
            buffer.clear();
            value.remove_prefix(fill);
        }
        const auto* raw = reinterpret_cast<const unsigned char*>(value.data());
        std::size_t offset = 0;
        while (value.size() - offset >= BLOCK_BYTES) {
            uint32_t block[BLOCK_INTS];
            for (std::size_t i = 0; i < BLOCK_INTS; ++i) {
                const auto* p = raw + offset + 4 * i;
                block[i] = static_cast<uint32_t>(p[3])
                         | (static_cast<uint32_t>(p[2]) << 8)
                         | (static_cast<uint32_t>(p[1]) << 16)
                         | (static_cast<uint32_t>(p[0]) << 24);
            }
            transform(digest, block, transforms);
            offset += BLOCK_BYTES;
        }
        if (offset < value.size())
            buffer.append(value.data() + offset, value.size() - offset);
    };
    static constexpr char zero_digest[20] = {};
    feed(bytes.substr(0, digest_offset));
    feed(std::string_view(zero_digest, sizeof(zero_digest)));
    feed(bytes.substr(digest_offset + SlotDigest{}.size()));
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
    SlotDigest result{};
    for (std::size_t i = 0; i < 5; ++i) {
        result[4 * i + 0] = static_cast<unsigned char>((digest[i] >> 24) & 0xffu);
        result[4 * i + 1] = static_cast<unsigned char>((digest[i] >> 16) & 0xffu);
        result[4 * i + 2] = static_cast<unsigned char>((digest[i] >> 8) & 0xffu);
        result[4 * i + 3] = static_cast<unsigned char>(digest[i] & 0xffu);
    }
    return result;
}
struct DisplayView {
    std::uint64_t capture_point = 0, created_utc_seconds = 0;
    std::string_view label, description;
};
class Source : public SlotReferenceCatalog {
public:
    virtual const SlotHeader& header() const noexcept = 0;
    virtual DisplayView display() const noexcept = 0;
    virtual std::size_t domain_count() const noexcept = 0;
    virtual SlotDomainView domain(std::size_t index) const = 0;
    const SlotDomainCodec* codec(std::size_t index, const SlotSchema& schema) const {
        const auto value = domain(index);
        const auto found = schema.codecs.find(value.id);
        return found != schema.codecs.end() && found->second.accepts_version(value.version) ? &found->second : nullptr;
    }
    std::size_t find_domain(std::uint32_t id) const {
        std::size_t first = 0, end = domain_count();
        while (first < end) {
            const auto middle = first + (end - first) / 2;
            if (domain(middle).id < id) first = middle + 1;
            else end = middle;
        }
        return first < domain_count() && domain(first).id == id ? first : domain_count();
    }
    bool contains(SlotObject value) const noexcept override {
        if (equal(value, container_root)) return true;
        std::size_t first = 0, end = object_count();
        while (first < end) {
            const auto middle = first + (end - first) / 2;
            if (less(object(middle), value)) first = middle + 1;
            else end = middle;
        }
        return first < object_count() && equal(object(first), value);
    }
    bool contains(SlotReference value) const noexcept override {
        std::size_t first = 0, end = reference_count();
        while (first < end) {
            const auto middle = first + (end - first) / 2;
            if (less(reference(middle), value)) first = middle + 1;
            else end = middle;
        }
        return first < reference_count() && equal(reference(first), value);
    }
};
class RecordSource final : public Source {
public:
    explicit RecordSource(const SlotRecord& record) : record_(record) {}
    const SlotHeader& header() const noexcept override { return record_.header; }
    DisplayView display() const noexcept override {
        return {record_.display.capture_point, record_.display.created_utc_seconds,
                record_.display.label, record_.display.description};
    }
    std::size_t domain_count() const noexcept override { return record_.domains.size(); }
    SlotDomainView domain(std::size_t index) const override {
        const auto& value = record_.domains.at(index);
        return {value.id, value.version, value.flags, value.payload};
    }
    std::size_t object_count() const noexcept override { return record_.objects.size(); }
    SlotObject object(std::size_t index) const override { return record_.objects.at(index); }
    std::size_t reference_count() const noexcept override { return record_.references.size(); }
    SlotReference reference(std::size_t index) const override { return record_.references.at(index); }
private:
    const SlotRecord& record_;
};
class WireSource final : public Source {
public:
    WireSource(std::string_view bytes, SlotLimits limits) : bytes_(bytes) {
        if (bytes.size() > limits.container_bytes) throw std::length_error("slot container exceeds byte budget");
        if (bytes.size() < header_bytes || bytes.substr(0, magic.size()) != magic)
            throw std::invalid_argument("invalid or truncated slot header");
        if (word(bytes, 8, 2) != 1 || word(bytes, 10, 2) != 0 || word(bytes, 12, 4) != header_bytes)
            throw std::invalid_argument("unsupported slot format version/header size");
        if (word(bytes, 16, 4) || word(bytes, 180, 4)) throw std::invalid_argument("unsupported slot header flags/reserved");
        if (word(bytes, 152, 4) != checksum_sha1 || word(bytes, 156, 4) != checksum_version)
            throw std::invalid_argument("unsupported slot integrity algorithm/version");
        if (word(bytes, 56, 8) != bytes.size() - header_bytes)
            throw std::invalid_argument("slot payload length/trailing bytes mismatch");
        domains_ = static_cast<std::size_t>(word(bytes, 20, 4));
        objects_ = static_cast<std::size_t>(word(bytes, 24, 4));
        references_ = static_cast<std::size_t>(word(bytes, 28, 4));
        if (domains_ > limits.domains || objects_ > limits.objects || references_ > limits.references)
            throw std::length_error("slot table count exceeds budget");
        object_offset_ = add(header_bytes, multiply(domains_, domain_entry_bytes, bytes.size()), bytes.size());
        reference_offset_ = add(object_offset_, multiply(objects_, object_entry_bytes, bytes.size()), bytes.size());
        const auto metadata_offset = add(reference_offset_, multiply(references_, reference_entry_bytes, bytes.size()), bytes.size());
        const auto metadata_bytes = static_cast<std::size_t>(word(bytes, 124, 4));
        if (metadata_bytes < 16 || metadata_bytes > limits.display_bytes)
            throw std::length_error("slot display metadata exceeds budget");
        domain_payload_offset_ = add(metadata_offset, metadata_bytes, bytes.size());
        header_.generation = word(bytes, 32, 8);
        header_.capture_point = word(bytes, 40, 8);
        header_.logical_time_us = word(bytes, 48, 8);
        auto& identity = header_.compatibility;
        identity.resource_identity_version = static_cast<std::uint32_t>(word(bytes, 64, 4));
        identity.resource_collection_sha1 = digest_at(bytes, 68);
        identity.parser_id = static_cast<std::uint32_t>(word(bytes, 88, 4));
        identity.parser_version = static_cast<std::uint32_t>(word(bytes, 92, 4));
        identity.encoding_id = static_cast<std::uint32_t>(word(bytes, 96, 4));
        identity.encoding_version = static_cast<std::uint32_t>(word(bytes, 100, 4));
        identity.parser_configuration_sha1 = digest_at(bytes, 104);
        header_.thumbnail_image = word(bytes, 128, 8);
        header_.thumbnail_capture_point = word(bytes, 136, 8);
        display_.capture_point = word(bytes, 144, 8);
        const auto metadata = bytes.substr(metadata_offset, metadata_bytes);
        display_.created_utc_seconds = word(metadata, 0, 8);
        std::size_t cursor = 8;
        const auto string = [&]() {
            const auto length = static_cast<std::size_t>(word(metadata, cursor, 4));
            cursor += 4;
            if (length > limits.display_string_bytes) throw std::length_error("slot display string exceeds budget");
            const auto end = add(cursor, length, metadata.size());
            const auto result = metadata.substr(cursor, length);
            cursor = end;
            return result;
        };
        display_.label = string(); display_.description = string();
        if (cursor != metadata.size()) throw std::invalid_argument("slot metadata has trailing bytes");
        std::size_t expected = domain_payload_offset_;
        for (std::size_t i = 0; i < domains_; ++i) {
            const auto entry = header_bytes + i * domain_entry_bytes;
            if (word(bytes, entry + 12, 4)) throw std::invalid_argument("slot domain reserved word is nonzero");
            const auto offset = word(bytes, entry + 16, 8), length = word(bytes, entry + 24, 8);
            if (offset != expected || length > limits.domain_bytes || length > bytes.size() - expected)
                throw std::invalid_argument("slot domain directory is overlapping, sparse or out of bounds");
            expected += static_cast<std::size_t>(length);
        }
        if (expected != bytes.size()) throw std::invalid_argument("slot domain payload has trailing bytes");
    }
    const SlotHeader& header() const noexcept override { return header_; }
    DisplayView display() const noexcept override { return display_; }
    std::size_t domain_count() const noexcept override { return domains_; }
    SlotDomainView domain(std::size_t index) const override {
        if (index >= domains_) throw std::out_of_range("slot domain index");
        const auto offset = header_bytes + index * domain_entry_bytes;
        return {static_cast<std::uint32_t>(word(bytes_, offset, 4)),
                static_cast<std::uint32_t>(word(bytes_, offset + 4, 4)),
                static_cast<std::uint32_t>(word(bytes_, offset + 8, 4)),
                bytes_.substr(static_cast<std::size_t>(word(bytes_, offset + 16, 8)),
                              static_cast<std::size_t>(word(bytes_, offset + 24, 8)))};
    }
    std::size_t object_count() const noexcept override { return objects_; }
    SlotObject object(std::size_t index) const override {
        if (index >= objects_) throw std::out_of_range("slot object index");
        return object_at(object_offset_ + index * object_entry_bytes);
    }
    std::size_t reference_count() const noexcept override { return references_; }
    SlotReference reference(std::size_t index) const override {
        if (index >= references_) throw std::out_of_range("slot reference index");
        const auto offset = reference_offset_ + index * reference_entry_bytes;
        return {object_at(offset), object_at(offset + object_entry_bytes)};
    }
private:
    SlotObject object_at(std::size_t offset) const {
        return {static_cast<std::uint32_t>(word(bytes_, offset, 4)), word(bytes_, offset + 4, 8)};
    }
    std::string_view bytes_;
    SlotHeader header_;
    DisplayView display_;
    std::size_t domains_ = 0, objects_ = 0, references_ = 0;
    std::size_t object_offset_ = 0, reference_offset_ = 0, domain_payload_offset_ = 0;
};
void schema_checked(const SlotSchema& schema, SlotLimits limits) {
    compatibility(schema.compatibility);
    if (schema.codecs.size() > limits.domains) throw std::length_error("slot codec registry exceeds budget");
    for (const auto& pair : schema.codecs) {
        if (!pair.first || !pair.second.version || !pair.second.payload_bytes
            || pair.second.payload_bytes > SlotLimits::maximum_domain_bytes || !pair.second.validate)
            throw std::invalid_argument("slot codec requires version, budget and pure validator");
        if (pair.second.legacy_versions.size() > 16)
            throw std::length_error("slot codec legacy version registry exceeds budget");
        std::uint32_t prior = 0;
        for (const auto version : pair.second.legacy_versions) {
            if (!version || version <= prior || version >= pair.second.version)
                throw std::invalid_argument("slot codec legacy versions must be unique increasing earlier versions");
            prior = version;
        }
    }
}
std::size_t preflight(const Source& source, const SlotSchema& schema, SlotLimits limits) {
    const auto& header = source.header();
    compatibility(header.compatibility);
    if (!equal(header.compatibility, schema.compatibility))
        throw std::invalid_argument("slot resource/parser/encoding identity mismatch");
    if (!header.generation || !header.capture_point)
        throw std::invalid_argument("slot generation and capture point must be nonzero");
    const auto display = source.display();
    if (display.capture_point != header.capture_point || !header.thumbnail_image
        || header.thumbnail_capture_point != header.capture_point)
        throw std::invalid_argument("slot state, metadata and thumbnail capture points differ or are absent");
    if (display.label.size() > limits.display_string_bytes || display.description.size() > limits.display_string_bytes)
        throw std::length_error("slot display string exceeds budget");
    const auto metadata_bytes = add(add(16, display.label.size(), limits.display_bytes),
                                    display.description.size(), limits.display_bytes);
    valid_utf8(display.label); valid_utf8(display.description);
    if (source.domain_count() > limits.domains || source.object_count() > limits.objects
        || source.reference_count() > limits.references)
        throw std::length_error("slot table count exceeds budget");
    std::size_t bytes = header_bytes;
    bytes = add(bytes, multiply(source.domain_count(), domain_entry_bytes, limits.container_bytes), limits.container_bytes);
    bytes = add(bytes, multiply(source.object_count(), object_entry_bytes, limits.container_bytes), limits.container_bytes);
    bytes = add(bytes, multiply(source.reference_count(), reference_entry_bytes, limits.container_bytes), limits.container_bytes);
    bytes = add(bytes, metadata_bytes, limits.container_bytes);
    std::uint32_t previous = 0;
    for (std::size_t i = 0; i < source.domain_count(); ++i) {
        const auto domain = source.domain(i);
        if (!domain.id || domain.id <= previous || !domain.version)
            throw std::invalid_argument("slot domain IDs must be unique/sorted with nonzero versions");
        previous = domain.id;
        if (domain.flags != slot_required_domain && domain.flags != slot_skippable_annotation)
            throw std::invalid_argument("unsupported slot domain flags");
        if (domain.flags == slot_skippable_annotation && domain.id < slot_annotation_domain_begin)
            throw std::invalid_argument("only independent annotation domains may be skippable");
        // A reusable codec declares its own hard extent. Tighter per-request
        // admission intersects that extent for actual payloads, not the codec
        // registration itself; a small value remains valid under a wide schema.
        if (domain.payload.empty() || domain.payload.size() > limits.domain_bytes)
            throw std::length_error("slot domain " + std::to_string(domain.id) + " has "
                + (domain.payload.empty() ? "absent" : "excessive") + " payload ("
                + std::to_string(domain.payload.size()) + " bytes)");
        bytes = add(bytes, domain.payload.size(), limits.container_bytes);
        const auto* codec = source.codec(i, schema);
        if (domain.flags == slot_required_domain && !codec)
            throw std::invalid_argument("unknown or unsupported required slot domain/codec version");
        if (codec && domain.payload.size() > codec->payload_bytes)
            throw std::length_error("slot domain exceeds codec byte budget");
    }
    for (std::uint32_t id = 1; id <= 9; ++id) {
        const auto index = source.find_domain(id);
        if (index == source.domain_count() || source.domain(index).flags != slot_required_domain)
            throw std::invalid_argument("slot lacks a complete required state domain");
    }
    for (std::size_t i = 0; i < source.object_count(); ++i) {
        const auto object = source.object(i);
        const auto domain = source.find_domain(object.domain);
        if (!object.domain || !object.id || domain == source.domain_count()
            || source.domain(domain).flags != slot_required_domain
            || (i && !less(source.object(i - 1), object)))
            throw std::invalid_argument("slot object declarations are invalid, duplicate, unsorted or skippable");
    }
    const SlotObject thumbnail{static_cast<std::uint32_t>(SlotDomainId::images), header.thumbnail_image};
    if (!source.contains(thumbnail) || !source.contains(SlotReference{container_root, thumbnail}))
        throw std::invalid_argument("slot thumbnail lacks shared image object/reference");
    for (std::size_t i = 0; i < source.reference_count(); ++i) {
        const auto reference = source.reference(i);
        if (!source.contains(reference.from) || !source.contains(reference.to)
            || reference.to.domain == 0 || (reference.from.domain == 0 && !equal(reference.to, thumbnail))
            || (i && !less(source.reference(i - 1), reference)))
            throw std::invalid_argument("slot references are dangling, duplicate, unsorted or invalid root links");
    }
    return bytes;
}
void validators(const Source& source, const SlotSchema& schema) {
    for (std::size_t i = 0; i < source.domain_count(); ++i)
        if (const auto* codec = source.codec(i, schema)) codec->validate(source.domain(i), source);
    if (schema.joint_validate) {
        std::vector<SlotDomainView> domains;
        domains.reserve(source.domain_count());
        for (std::size_t i = 0; i < source.domain_count(); ++i)
            domains.push_back(source.domain(i));
        schema.joint_validate(source.header(), domains, source);
    }
}
void append_object(std::string& bytes, SlotObject object) {
    append(bytes, object.domain, 4); append(bytes, object.id, 8);
}
}

void validate_portable_slot(const SlotRecord& record, const SlotSchema& schema, SlotLimits limits) {
    limits = limits_checked(limits); schema_checked(schema, limits);
    const RecordSource source(record);
    (void)preflight(source, schema, limits);
    validators(source, schema);
}
std::string encode_portable_slot(const SlotRecord& record, const SlotSchema& schema, SlotLimits limits) {
    limits = limits_checked(limits); schema_checked(schema, limits);
    const RecordSource source(record);
    const auto total = preflight(source, schema, limits);
    validators(source, schema);
    const auto& header = record.header;
    const auto& identity = header.compatibility;
    const auto metadata_bytes = 16 + record.display.label.size() + record.display.description.size();
    std::string bytes;
    bytes.reserve(total);
    bytes.append(magic);
    append(bytes, 1, 2); append(bytes, 0, 2); append(bytes, header_bytes, 4); append(bytes, 0, 4);
    append(bytes, record.domains.size(), 4); append(bytes, record.objects.size(), 4); append(bytes, record.references.size(), 4);
    append(bytes, header.generation, 8); append(bytes, header.capture_point, 8); append(bytes, header.logical_time_us, 8);
    append(bytes, total - header_bytes, 8);
    append(bytes, identity.resource_identity_version, 4); append(bytes, identity.resource_collection_sha1);
    append(bytes, identity.parser_id, 4); append(bytes, identity.parser_version, 4);
    append(bytes, identity.encoding_id, 4); append(bytes, identity.encoding_version, 4);
    append(bytes, identity.parser_configuration_sha1);
    append(bytes, metadata_bytes, 4); append(bytes, header.thumbnail_image, 8);
    append(bytes, header.thumbnail_capture_point, 8); append(bytes, record.display.capture_point, 8);
    append(bytes, checksum_sha1, 4); append(bytes, checksum_version, 4); append(bytes, SlotDigest{}); append(bytes, 0, 4);
    std::size_t offset = header_bytes + record.domains.size() * domain_entry_bytes
        + record.objects.size() * object_entry_bytes + record.references.size() * reference_entry_bytes + metadata_bytes;
    for (const auto& domain : record.domains) {
        append(bytes, domain.id, 4); append(bytes, domain.version, 4); append(bytes, domain.flags, 4); append(bytes, 0, 4);
        append(bytes, offset, 8); append(bytes, domain.payload.size(), 8); offset += domain.payload.size();
    }
    for (const auto object : record.objects) append_object(bytes, object);
    for (const auto reference : record.references) { append_object(bytes, reference.from); append_object(bytes, reference.to); }
    append(bytes, record.display.created_utc_seconds, 8);
    append(bytes, record.display.label.size(), 4); bytes.append(record.display.label);
    append(bytes, record.display.description.size(), 4); bytes.append(record.display.description);
    for (const auto& domain : record.domains) bytes.append(domain.payload);
    if (bytes.size() != total) throw std::logic_error("slot serializer size mismatch");
    const auto hash = integrity(bytes);
    std::copy(hash.begin(), hash.end(), bytes.begin() + digest_offset);
    return bytes;
}
SlotRecord decode_portable_slot(std::string_view bytes, const SlotSchema& schema, SlotLimits limits) {
    limits = limits_checked(limits); schema_checked(schema, limits);
    const WireSource source(bytes, limits);
    if (preflight(source, schema, limits) != bytes.size()) throw std::invalid_argument("slot size mismatch");
    if (digest_at(bytes, digest_offset) != integrity(bytes)) throw std::invalid_argument("slot integrity mismatch");
    validators(source, schema);
    // Only validated, bounded values are materialized. Unknown independent
    // annotations are intentionally omitted, never carried as trusted state.
    SlotRecord result;
    result.header = source.header();
    const auto display = source.display();
    result.display = {display.capture_point, display.created_utc_seconds,
                      std::string(display.label), std::string(display.description)};
    result.domains.reserve(source.domain_count());
    for (std::size_t i = 0; i < source.domain_count(); ++i) {
        if (!source.codec(i, schema)) continue;
        const auto domain = source.domain(i);
        result.domains.push_back({domain.id, domain.version, domain.flags, std::string(domain.payload)});
    }
    result.objects.reserve(source.object_count());
    for (std::size_t i = 0; i < source.object_count(); ++i) result.objects.push_back(source.object(i));
    result.references.reserve(source.reference_count());
    for (std::size_t i = 0; i < source.reference_count(); ++i) result.references.push_back(source.reference(i));
    return result;
}
} // namespace selenis
