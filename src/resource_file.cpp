// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/resource_file.hpp"
#include "selenis/packs.hpp"
#include "pf8_payload.hpp"
#include "resource_stream.hpp"
#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
constexpr std::size_t maximum_name_bytes = 16 * 1024;
std::size_t prefix_size(std::string_view bytes) noexcept {
    const auto end = bytes.find('\0');
    return end == bytes.npos ? bytes.size() : end;
}
bool separator(char byte, bool backslash) noexcept {
    return byte == '/' || (backslash && byte == '\\');
}
bool add_offset(std::uint64_t base, std::int64_t offset, std::uint64_t& result) noexcept {
    constexpr auto maximum = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    if (offset >= 0) {
        const auto delta = static_cast<std::uint64_t>(offset);
        if (base > maximum || delta > maximum - base) return false;
        result = base + delta;
    } else {
        const auto delta = static_cast<std::uint64_t>(-(offset + 1)) + 1;
        if (delta > base) return false;
        result = base - delta;
    }
    return true;
}
}
ResourceFileName::ResourceFileName(std::string_view value, EngineCharset charset, bool backslash)
    : charset_(engine_charset(static_cast<std::int32_t>(charset))), backslash_separator_(backslash) {
    if (value.size() > maximum_name_bytes) throw std::length_error("filename byte budget exceeded");
    const auto end = prefix_size(value);
    for (std::size_t i = 0; i < end;) {
        const auto span = engine_character_size(charset_, value.substr(0, end), i);
        if (!span) break;
        if (span == 1 && separator(value[i], backslash)) basename_ = i + 1;
        i += span;
    }
    for (std::size_t i = basename_; i < end;) {
        const auto token = engine_read_string(charset_, value.substr(i, end - i), '.',
                                             {maximum_name_bytes, maximum_name_bytes});
        if (!token.delimiter_found) break;
        i += token.next + 1;
        extension_ = i;
    }
    value_ = std::string(value);
}
std::string ResourceFileName::extension() const {
    return extension_ ? value_.substr(*extension_) : std::string{};
}
std::string ResourceFileName::without_extension() const {
    return extension_ ? value_.substr(0, *extension_ - 1) : value_;
}
std::string ResourceFileName::optimized() const {
    const auto end = prefix_size(value_);
    std::vector<std::string> parts;
    const EngineSplitLimits limits{{maximum_name_bytes, maximum_name_bytes}, maximum_name_bytes + 1};
    std::vector<std::string> slash_parts;
    engine_explode_append(charset_, std::string_view(value_).substr(0, end), "/", {}, slash_parts, limits);
    for (std::size_t i = 0; i < slash_parts.size(); ++i) {
        std::vector<std::string> components;
        if (backslash_separator_)
            engine_explode_append(charset_, slash_parts[i], "\\", {}, components, limits);
        else components.push_back(std::move(slash_parts[i]));
        for (std::size_t j = 0; j < components.size(); ++j) {
            auto& part = components[j];
            const char trailing = j + 1 < components.size() ? '\\' : i + 1 < slash_parts.size() ? '/' : '\0';
            if (part == "..") { if (!parts.empty()) parts.pop_back(); }
            else if (part != "." && (trailing || !part.empty())) {
                if (trailing) part.push_back(trailing);
                parts.push_back(std::move(part));
            }
        }
    }
    std::string result;
    engine_implode_append(parts, {}, result, {maximum_name_bytes, maximum_name_bytes});
    return result;
}
ResourceFile::ResourceFile(EngineCharset charset)
    : charset_(engine_charset(static_cast<std::int32_t>(charset))) {}
void ResourceFile::set_charset(EngineCharset charset) {
    require_idle();
    charset_ = engine_charset(static_cast<std::int32_t>(charset));
}
void ResourceFile::require_idle() const {
    if (reading_) throw std::logic_error("resource file mutation/read during its read callback is unsupported");
}
void ResourceFile::disable_decryption(bool value) {
    require_idle(); decryption_disabled_ = value;
}
bool ResourceFile::open(const Resources& sources, std::string_view path, ResourceStreamLimits limits) {
    require_idle();
    close();
    detail::validate_stream_limits(limits);
    if (prefix_size(path) == 0) return false;
    ResourceFileName name(path, charset_, true);
    const auto normalized = name.optimized();
    const auto key = resource_key(engine_to_utf8(charset_, normalized, {maximum_name_bytes, 1024}));
    auto source = sources.open_file_source(key, limits);
    if (!source) return false;
    open_source(std::move(*source), std::string(path), limits);
    return true;
}
void ResourceFile::open_source(ResourceFileSource source, std::string path, ResourceStreamLimits limits) {
    require_idle();
    close();
    detail::validate_stream_limits(limits);
    const auto maximum = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    if (!source.read_at || !source.max_read_bytes || source.backing_bytes > maximum
        || source.member_offset > source.backing_bytes
        || source.member_bytes > source.backing_bytes - source.member_offset
        || source.member_bytes > limits.max_file_bytes
        || (!source.pack_member && (source.member_offset || source.member_bytes != source.backing_bytes || source.mask)))
        throw std::invalid_argument("resource file source extent or read contract is invalid");
    if (path.empty() || path.size() > maximum_name_bytes || source.selected_path.size() > maximum_name_bytes)
        throw std::length_error("resource file path metadata exceeds budget");
    source.max_read_bytes = std::min(source.max_read_bytes, limits.max_read_bytes);
    const auto initial = source.member_offset;
    source_ = std::move(source);
    specified_path_ = std::move(path);
    backing_position_ = initial;
}
const std::string& ResourceFile::selected_path() const noexcept {
    static const std::string empty;
    return source_ ? source_->selected_path : empty;
}
std::size_t ResourceFile::max_read_bytes() const noexcept {
    return source_ ? source_->max_read_bytes : 0;
}
std::int64_t ResourceFile::size() const noexcept {
    return source_ ? static_cast<std::int64_t>(source_->member_bytes) : -1;
}
std::int64_t ResourceFile::tell() const noexcept {
    if (!source_) return -1;
    if (source_->pack_member)
        return PackMemberExtent{source_->member_offset, source_->member_bytes}.tell(
            static_cast<std::int64_t>(backing_position_));
    return static_cast<std::int64_t>(backing_position_);
}
std::size_t ResourceFile::read(void* destination, std::size_t count) {
    require_idle();
    if (!source_) return 0;
    if (count > source_->max_read_bytes) throw std::length_error("resource file read byte budget exceeded");
    if (count && !destination) throw std::invalid_argument("resource file destination is null");
    const auto relative = tell();
    if (relative < 0) throw std::out_of_range("resource file cursor is outside its member");
    const auto remaining = source_->member_bytes - std::min<std::uint64_t>(relative, source_->member_bytes);
    const auto amount = static_cast<std::size_t>(std::min<std::uint64_t>(count, remaining));
    if (!amount) return 0;
    struct Reading {
        bool& flag;
        explicit Reading(bool& value) : flag(value) { flag = true; }
        ~Reading() { flag = false; }
    } guard(reading_);
    const auto actual = source_->read_at(backing_position_, destination, amount);
    if (actual > amount) throw std::runtime_error("resource file source exceeded requested read");
    if (source_->mask && !decryption_disabled_)
        detail::xor_pf8_payload(destination, actual, *source_->mask, static_cast<std::uint64_t>(relative));
    backing_position_ += actual;
    return actual;
}
std::int32_t ResourceFile::seek(Origin origin, std::int64_t offset) {
    require_idle();
    if (!source_) return -1;
    std::uint64_t base;
    switch (origin) {
    case Origin::set: base = source_->member_offset; break;
    case Origin::current: base = backing_position_; break;
    case Origin::end: base = source_->member_offset + source_->member_bytes; break;
    default: throw std::invalid_argument("resource file seek origin is invalid");
    }
    std::uint64_t next;
    if (!add_offset(base, offset, next)) return -1;
    if (source_->pack_member && origin == Origin::current
        && (next < source_->member_offset || next > source_->member_offset + source_->member_bytes))
        return 0;
    backing_position_ = next;
    return 0;
}
std::int32_t ResourceFile::close() noexcept {
    if (reading_) return -1;
    const auto result = source_ ? 0 : -1;
    source_.reset();
    specified_path_.clear();
    backing_position_ = 0;
    return result;
}
std::optional<std::string> read_resource_file(const Resources& sources, std::string_view path,
                                             std::size_t max_bytes, EngineCharset charset) {
    if (!max_bytes || max_bytes > maximum_script_bytes)
        throw std::invalid_argument("resource whole-file budget is invalid");
    ResourceStreamLimits limits;
    limits.max_file_bytes = max_bytes;
    limits.max_buffer_bytes = max_bytes;
    ResourceFile file(charset);
    if (!file.open(sources, path, limits)) return std::nullopt;
    std::string bytes(static_cast<std::size_t>(file.size()), '\0');
    std::size_t done = 0;
    while (done < bytes.size()) {
        const auto amount = std::min(bytes.size() - done, file.max_read_bytes());
        const auto actual = file.read(bytes.data() + done, amount);
        if (actual != amount) throw std::runtime_error("resource whole-file read was physically truncated");
        done += actual;
    }
    return bytes;
}
}
