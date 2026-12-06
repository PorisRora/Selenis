// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/asb.hpp"
#include "selenis/resources.hpp"
#include "script_text.hpp"
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
constexpr auto maximum_records = capacity::blocks;
constexpr std::size_t maximum_identifier_bytes = 128;
constexpr std::size_t maximum_value_bytes = 16 * 1024;
constexpr std::size_t maximum_attributes = 128;
constexpr std::size_t maximum_tag_bytes = 64 * 1024;
constexpr std::size_t maximum_decoded_bytes = 16 * 1024 * 1024;

enum class TextRole { label, command_name, parameter_key, value };
const char* role_name(TextRole role) {
    switch (role) {
    case TextRole::label: return "label";
    case TextRole::command_name: return "tag name";
    case TextRole::parameter_key: return "parameter key";
    case TextRole::value: return "parameter value";
    }
    throw std::logic_error("unsupported ASB field role");
}

bool valid_value(std::string_view text) {
    namespace peg = tao::pegtl;
    using character = peg::sor<peg::range<0x20, 0x7e>, peg::one<'\t', '\r', '\n'>,
                               peg::utf8::range<0x80, 0x10ffff>>;
    using complete = peg::seq<peg::star<character>, peg::eof>;
    peg::memory_input<> input(text, "ASB value");
    return peg::parse<complete>(input);
}

class Reader {
public:
    Reader(std::string_view bytes, std::string_view source, IdentifierPolicy policy)
        : bytes_(bytes), source_(source), policy_(policy) {}
    std::size_t position() const noexcept { return position_; }
    void record(std::size_t index) noexcept { record_index_ = index; in_record_ = true; }

    [[noreturn]] void invalid(std::string_view message) const {
        throw std::invalid_argument(context() + std::string(message));
    }
    [[noreturn]] void limit(std::string_view message) const {
        throw std::length_error(context() + std::string(message));
    }
    std::uint32_t number() {
        const auto raw = take(4);
        std::uint32_t value = 0;
        for (unsigned index = 0; index != 4; ++index)
            value |= static_cast<std::uint32_t>(static_cast<unsigned char>(raw[index])) << (index * 8);
        return value;
    }
    std::string text(std::size_t maximum, TextRole text_role, std::string_view command = {}) {
        const bool identifier = text_role != TextRole::value;
        const auto* role = role_name(text_role);
        const auto length = static_cast<std::size_t>(number());
        const auto payload_begin = position_;
        const auto field_error = [role, payload_begin](const char* message) {
            return std::string(role) + " payload at byte " + std::to_string(payload_begin) + ": " + message;
        };
        if (length > maximum) limit(field_error("string exceeds role byte limit"));
        if (identifier && !length) invalid(field_error("identifier is empty"));
        const auto remaining = bytes_.size() - position_;
        if (!remaining || length > remaining - 1) invalid(field_error("truncated string extent"));
        const auto raw = take(length + 1);
        if (raw[length] != '\0') invalid(field_error("string has no final zero terminator"));
        // Rev3294's ASB reader consumes the full declared field, then assigns
        // from a C string. Validate the published prefix, not discarded bytes.
        const auto physical = raw.substr(0, length);
        const auto payload = physical.substr(0, physical.find('\0'));
        if (identifier && payload.empty()) invalid(field_error("identifier is empty"));
        if (identifier) {
            const bool reserved = (text_role == TextRole::command_name && conditional_command(payload))
                || (text_role == TextRole::parameter_key && conditional_index_field(command, payload));
            if (!reserved && !detail::valid_script_name(payload, policy_)) {
                for (const unsigned char byte : payload)
                    if (byte < 0x20 || byte == 0x7f)
                        invalid(field_error("identifier contains ASCII control byte"));
                invalid(field_error("identifier requires valid UTF-8"));
            }
        } else if (!valid_value(payload)) {
            invalid(field_error("value requires valid UTF-8 within its role control policy"));
        }
        return std::string(payload);
    }
private:
    std::string_view take(std::size_t count) {
        if (count > bytes_.size() - position_) invalid("truncated scalar");
        const auto result = bytes_.substr(position_, count);
        position_ += count;
        return result;
    }
    std::string context() const {
        std::string result = "ASB " + std::string(source_) + " at byte " + std::to_string(position_);
        if (in_record_) result += " (record " + std::to_string(record_index_) + ")";
        return result + ": ";
    }
    std::string_view bytes_, source_;
    const IdentifierPolicy policy_;
    std::size_t position_ = 5, record_index_ = 0;
    bool in_record_ = false;
};
}

AsbDocument decode_asb(std::string_view bytes, std::string_view source_key, IdentifierPolicy policy) {
    if (policy != IdentifierPolicy::strict_utf8 && policy != IdentifierPolicy::bounded_bytes)
        throw std::invalid_argument("ASB identifier policy is unsupported");
    if (bytes.size() > maximum_script_bytes) throw std::length_error("ASB input exceeds the script byte budget");
    if (bytes.size() < 9 || bytes.substr(0, 5) != std::string_view("ASB\0\0", 5))
        throw std::invalid_argument("ASB requires at least 9 bytes and the canonical ASB/zero/zero header");
    for (const unsigned char byte : source_key)
        if (byte < 0x20 || byte > 0x7e) throw std::invalid_argument("ASB source key must be printable ASCII");
    AsbDocument document;
    document.source = resource_key(source_key);
    auto decoded_bytes = document.source.size();
    Reader reader(bytes, document.source, policy);
    document.serialized_record_count = reader.number();
    if (document.serialized_record_count > maximum_records) reader.limit("record count exceeds the script budget");
    document.blocks.reserve(document.serialized_record_count);
    document.record_offsets.reserve(document.serialized_record_count);
    for (std::size_t index = 0; index < document.serialized_record_count; ++index) {
        reader.record(index);
        const auto offset = reader.position();
        const auto kind = reader.number();
        if (kind != 0 && kind != 1) reader.invalid("unsupported record kind");
        auto name = reader.text(maximum_identifier_bytes, kind == 1 ? TextRole::label : TextRole::command_name);
        if (kind == 1) {
            if (document.labels.find(name) == document.labels.end()) {
                if (document.labels.size() == capacity::labels)
                    reader.limit("label count exceeds the script budget");
                if (name.size() > maximum_decoded_bytes - decoded_bytes)
                    reader.limit("decoded payload exceeds 16 MiB");
                decoded_bytes += name.size();
            }
            document.labels.insert_or_assign(std::move(name), document.blocks.size());
            continue;
        }
        const auto bits = reader.number();
        const auto line = bits <= static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())
            ? static_cast<std::int64_t>(bits) : static_cast<std::int64_t>(bits) - 4294967296LL;
        if (line < -1) reader.invalid("source line is below -1");
        const auto count = reader.number();
        if (count > maximum_attributes) reader.limit("attribute count exceeds 128");
        ScriptTag block{std::move(name), {}, document.source, static_cast<std::int32_t>(line)};
        auto block_bytes = block.name.size() + block.source.size();
        for (std::uint32_t attribute = 0; attribute < count; ++attribute) {
            auto key = reader.text(maximum_identifier_bytes, TextRole::parameter_key, block.name);
            auto value = reader.text(maximum_value_bytes, TextRole::value);
            if (block.parameters.find(key) == block.parameters.end()) {
                const auto extra = key.size() + value.size();
                if (extra > maximum_tag_bytes - block_bytes) reader.limit("tag bytes exceed 64 KiB including source");
                block.parameters.try_emplace(std::move(key), std::move(value));
                block_bytes += extra;
            }
        }
        try { validate_tag(block); }
        catch (const std::length_error& error) { reader.limit(error.what()); }
        catch (const std::invalid_argument& error) { reader.invalid(error.what()); }
        if (block_bytes > maximum_decoded_bytes - decoded_bytes)
            reader.limit("decoded payload exceeds 16 MiB including source copies");
        decoded_bytes += block_bytes;
        document.blocks.push_back(std::move(block));
        document.record_offsets.push_back(offset);
    }
    if (reader.position() != bytes.size()) reader.invalid("trailing bytes after declared records");
    return document;
}
}
