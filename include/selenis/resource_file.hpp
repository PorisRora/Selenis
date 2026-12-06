// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "encoding.hpp"
#include "resources.hpp"
#include <array>
#include <functional>
#include <optional>

namespace selenis {
// A provider-owned physical byte source. Reads return the actual number of
// bytes produced; the provider validates its handle, lifetime and IO errors.
// A pack source exposes raw archive bytes, never already-XORed member bytes.
struct ResourceFileSource {
    using ReadAt = std::function<std::size_t(std::uint64_t, void*, std::size_t)>;
    ReadAt read_at;
    std::uint64_t backing_bytes = 0;
    std::uint64_t member_offset = 0;
    std::uint64_t member_bytes = 0;
    bool pack_member = false;
    std::optional<std::array<unsigned char, 20>> mask;
    std::string selected_path;
    std::size_t max_read_bytes = 64 * 1024;
};

// Owned byte spelling plus the observed C-prefix filename scan. This helper
// has no filesystem authority; a lookup must still pass resource_key.
class ResourceFileName final {
public:
    explicit ResourceFileName(std::string_view value,
        EngineCharset charset = EngineCharset::utf8, bool backslash_separator = false);
    const std::string& value() const noexcept { return value_; }
    std::string extension() const;
    std::string without_extension() const;
    std::string optimized() const;
private:
    std::string value_;
    EngineCharset charset_;
    bool backslash_separator_;
    std::size_t basename_ = 0;
    std::optional<std::size_t> extension_;
};

// Serial reusable engine file receiver. Its cursor drives actual provider
// reads. This is separate from Lua's standard io.seek return/error contract.
class ResourceFile final {
public:
    enum class Origin { set, current, end };
    explicit ResourceFile(EngineCharset charset = EngineCharset::utf8);
    ResourceFile(const ResourceFile&) = delete;
    ResourceFile& operator=(const ResourceFile&) = delete;
    ResourceFile(ResourceFile&&) = delete;
    ResourceFile& operator=(ResourceFile&&) = delete;
    EngineCharset charset() const noexcept { return charset_; }
    void set_charset(EngineCharset charset);
    // Close the previous receiver first. Missing returns false, with an empty
    // receiver. Provider/conversion/admission errors propagate in that state.
    bool open(const Resources& sources, std::string_view path, ResourceStreamLimits limits = {});
    // Provider factory entry; admitted source and spelling must be owned.
    void open_source(ResourceFileSource source, std::string specified_path,
                     ResourceStreamLimits limits = {});
    bool is_open() const noexcept { return source_.has_value(); }
    const std::string& specified_path() const noexcept { return specified_path_; }
    const std::string& selected_path() const noexcept;
    std::size_t max_read_bytes() const noexcept;
    std::int64_t size() const noexcept;
    std::int64_t tell() const noexcept;
    std::size_t read(void* destination, std::size_t count);
    // SET/END may produce a position beyond a member. Tell then returns -1.
    // A member CUR outside its extent succeeds without changing the cursor.
    std::int32_t seek(Origin origin, std::int64_t offset);
    void disable_decryption(bool value);
    bool decryption_disabled() const noexcept { return decryption_disabled_; }
    // 0 closes a live receiver, -1 observes an empty or busy receiver. A read
    // callback cannot close/rebind this receiver. Charset
    // and the explicit decryption setting survive Close/Open.
    std::int32_t close() noexcept;
private:
    EngineCharset charset_;
    std::optional<ResourceFileSource> source_;
    std::string specified_path_;
    std::uint64_t backing_position_ = 0;
    bool decryption_disabled_ = false;
    bool reading_ = false;
    void require_idle() const;
};

// Bounded complete read for actual loaders. Missing stays missing; short
// physical bytes are rejected before the caller publishes a script/resource.
std::optional<std::string> read_resource_file(const Resources& sources,
    std::string_view path, std::size_t max_bytes = maximum_script_bytes,
    EngineCharset charset = EngineCharset::utf8);
}
