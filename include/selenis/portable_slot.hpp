// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {
// Original Bridge envelope; not the native memory-state or save-file wire.
// Domain producers own their real schemas and must reject unsupported state.
enum class SlotDomainId : std::uint32_t {
    script = 1, typed_variables_lua = 2, text_fonts = 3, dual_scene = 4,
    events_input = 5, audio = 6, clock_animation_rng = 7, video_views = 8,
    history = 9, images = 10, fonts = 11
};
inline constexpr std::uint32_t slot_required_domain = 1;
inline constexpr std::uint32_t slot_skippable_annotation = 2;
inline constexpr std::uint32_t slot_annotation_domain_begin = 0x80000000u;
using SlotDigest = std::array<unsigned char, 20>; // Existing SHA-1, not authentication.

struct SlotCompatibility {
    std::uint32_t resource_identity_version = 1;
    SlotDigest resource_collection_sha1{}; // Exact ordered bindings/content policy.
    std::uint32_t parser_id = 0, parser_version = 0;
    std::uint32_t encoding_id = 0, encoding_version = 0;
    SlotDigest parser_configuration_sha1{};
};
struct SlotHeader {
    SlotCompatibility compatibility;
    std::uint64_t generation = 0;
    std::uint64_t capture_point = 0; // One owning capture transaction, not an OS handle.
    std::uint64_t logical_time_us = 0;
    std::uint64_t thumbnail_image = 0; // PortableImageId in the shared images domain.
    std::uint64_t thumbnail_capture_point = 0;
};
struct SlotDisplayMetadata {
    std::uint64_t capture_point = 0;
    std::uint64_t created_utc_seconds = 0; // Display only; never a restored wall clock.
    std::string label;
    std::string description;
};
struct SlotObject {
    std::uint32_t domain = 0;
    std::uint64_t id = 0;
};
struct SlotReference {
    SlotObject from, to;
};
// The envelope declares stable archive IDs. Pure domain validators must also
// verify that these declarations agree with actual internal payload fields.
class SlotReferenceCatalog {
public:
    virtual ~SlotReferenceCatalog() = default;
    virtual std::size_t object_count() const noexcept = 0;
    virtual SlotObject object(std::size_t index) const = 0;
    virtual std::size_t reference_count() const noexcept = 0;
    virtual SlotReference reference(std::size_t index) const = 0;
    virtual bool contains(SlotObject object) const noexcept = 0;
    virtual bool contains(SlotReference reference) const noexcept = 0;
};
struct SlotDomainView {
    std::uint32_t id = 0, version = 0, flags = 0;
    std::string_view payload;
};
struct SlotDomain {
    std::uint32_t id = 0, version = 0, flags = slot_required_domain;
    std::string payload;
};
struct SlotRecord {
    SlotHeader header;
    SlotDisplayMetadata display;
    // All three tables must be strictly sorted and unique. Payload directory
    // uses increasing domain ID, objects (domain,id), refs (from,to).
    std::vector<SlotDomain> domains;
    std::vector<SlotObject> objects;
    std::vector<SlotReference> references;
};
struct SlotLimits {
    static constexpr std::size_t maximum_container_bytes = 256 * 1024 * 1024;
    static constexpr std::size_t maximum_domain_bytes = 192 * 1024 * 1024;
    static constexpr std::size_t maximum_domains = 64;
    static constexpr std::size_t maximum_objects = 65536;
    static constexpr std::size_t maximum_references = 262144;
    std::size_t container_bytes = maximum_container_bytes;
    std::size_t domain_bytes = maximum_domain_bytes;
    std::size_t domains = maximum_domains;
    std::size_t objects = maximum_objects;
    std::size_t references = maximum_references;
    std::size_t display_bytes = 64 * 1024;
    std::size_t display_string_bytes = 48 * 1024;
    std::size_t slot_name_bytes = 1024;
};
struct SlotDomainCodec {
    std::uint32_t version = 0;
    // Codec hard ceiling, at most SlotLimits::maximum_domain_bytes. An actual
    // payload must also fit the caller's possibly tighter domain/container
    // budget; narrowing that budget does not invalidate this reusable codec.
    std::size_t payload_bytes = 0;
    // Must be pure: no IO, Lua execution, live mutation, media publication or
    // escaped borrowed views. Owner validates complete schema, IDs and refs.
    std::function<void(SlotDomainView, const SlotReferenceCatalog&)> validate;
    // Explicit earlier versions understood by this same pure validator. Empty
    // retains exact-version admission; no wildcard or unvalidated migration.
    std::vector<std::uint32_t> legacy_versions{};
    bool accepts_version(std::uint32_t candidate) const noexcept {
        if (candidate == version) return true;
        for (const auto legacy : legacy_versions) if (candidate == legacy) return true;
        return false;
    }
};
struct SlotSchema {
    SlotCompatibility compatibility; // Exact required identity, no wildcard.
    std::map<std::uint32_t, SlotDomainCodec> codecs;
    // Pure cross-domain admission after structural/integrity preflight and
    // before materializing the envelope. Views borrow only for this call.
    std::function<void(const SlotHeader&, const std::vector<SlotDomainView>&,
        const SlotReferenceCatalog&)> joint_validate;
};

// Structural preflight (counts, lengths, offsets, refs and compatibility) is
// complete before domain callbacks or materialization. Unknown required domains
// reject. Only independent explicitly skippable annotations can be omitted.
std::string encode_portable_slot(const SlotRecord&, const SlotSchema&, SlotLimits = {});
SlotRecord decode_portable_slot(std::string_view bytes, const SlotSchema&, SlotLimits = {});
void validate_portable_slot(const SlotRecord&, const SlotSchema&, SlotLimits = {});

enum class SlotPublishDisposition { not_committed, conflict, committed, indeterminate };
struct SlotSaveTiming {
    std::uint64_t on_save_us = 0;
    std::uint64_t encode_us = 0;
    std::uint64_t slot_write_us = 0;
    std::uint64_t global_mirror_us = 0;
    std::uint64_t flush_calls = 0;
    std::uint64_t flush_us = 0;
};
struct SlotPublishResult {
    SlotPublishDisposition disposition = SlotPublishDisposition::not_committed;
    std::uint64_t visible_generation = 0;
    std::string detail;
    SlotSaveTiming timing{};
};
} // namespace selenis
