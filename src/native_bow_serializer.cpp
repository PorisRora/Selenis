// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/native_bow_serializer.hpp"
#include "selenis/backlog.hpp"
#include <cmath>
#include "selenis/font_state.hpp"
#include "script_text.hpp"

#include <lodepng.h>
#ifdef SELENIS_PNG_SYSTEM_ZLIB
#include <zlib.h>
#endif

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <set>
#include <stdexcept>
#include <unordered_map>

namespace selenis {
namespace {

constexpr std::uint32_t kBowVersion = 1003;
constexpr std::uint32_t kMaxBowUncompressedBytes = 32u * 1024u * 1024u;
constexpr std::uint32_t kMaxBowElements = 1u * 1024u * 1024u;

std::uint32_t read_u32_le(std::string_view bytes, std::size_t offset) {
    return static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset])) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 1])) << 8) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 2])) << 16) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 3])) << 24);
}

std::int32_t read_i32_le(std::string_view bytes, std::size_t offset) {
    return static_cast<std::int32_t>(read_u32_le(bytes, offset));
}

void append_u8(std::string& out, std::uint8_t value) {
    out.push_back(static_cast<char>(value));
}

void append_u32_le(std::string& out, std::uint32_t value) {
    out.push_back(static_cast<char>(value & 0xffu));
    out.push_back(static_cast<char>((value >> 8) & 0xffu));
    out.push_back(static_cast<char>((value >> 16) & 0xffu));
    out.push_back(static_cast<char>((value >> 24) & 0xffu));
}

void append_i32_le(std::string& out, std::int32_t value) {
    append_u32_le(out, static_cast<std::uint32_t>(value));
}

void append_string(std::string& out, std::string_view value) {
    append_u32_le(out, static_cast<std::uint32_t>(value.size()));
    out.append(value.data(), value.size());
}

std::string decompress_bow_body(std::string_view bytes, std::string_view expected_magic) {
    if (bytes.size() < 16) {
        throw std::invalid_argument("Native BOW archive is truncated");
    }
    if (bytes.substr(0, 4) != expected_magic) {
        throw std::invalid_argument("Native BOW magic mismatch");
    }
    const auto version = read_u32_le(bytes, 4);
    if (version != kBowVersion) {
        throw std::invalid_argument("Unsupported native BOW version");
    }
    const auto uncompressed_size = read_u32_le(bytes, 8);
    if (uncompressed_size < 8 || uncompressed_size > kMaxBowUncompressedBytes) {
        throw std::invalid_argument("Invalid native BOW uncompressed size");
    }
    auto settings = lodepng_default_decompress_settings;
    settings.max_output_size = uncompressed_size;
    unsigned char* output = nullptr;
    std::size_t out_size = 0;
    const unsigned err = lodepng_zlib_decompress(
        &output,
        &out_size,
        reinterpret_cast<const unsigned char*>(bytes.data() + 12),
        bytes.size() - 12,
        &settings);
    const std::unique_ptr<unsigned char, decltype(&std::free)> owner(output, &std::free);
    if (err == 83) {
        throw std::bad_alloc();
    }
    if (err != 0 || out_size != static_cast<std::size_t>(uncompressed_size)) {
        throw std::invalid_argument("Failed to decompress native BOW payload");
    }
    return std::string(reinterpret_cast<const char*>(output), out_size);
}

std::string compress_bow_body(std::string_view magic, std::string_view raw) {
    if (magic.size() != 4) {
        throw std::invalid_argument("BOW magic must be 4 bytes");
    }
    if (raw.size() > kMaxBowUncompressedBytes) {
        throw std::length_error("Native BOW uncompressed payload exceeds budget");
    }
#ifdef SELENIS_PNG_SYSTEM_ZLIB
    if (magic == "BOWS") {
        uLongf bytes = compressBound(static_cast<uLong>(raw.size()));
        std::string out;
        out.reserve(12 + bytes);
        out.append(magic);
        append_u32_le(out,kBowVersion);
        append_u32_le(out,static_cast<std::uint32_t>(raw.size()));
        out.resize(12 + bytes);
        const int status = compress2(reinterpret_cast<Bytef*>(out.data()+12), &bytes,
            reinterpret_cast<const Bytef*>(raw.data()), static_cast<uLong>(raw.size()), Z_BEST_SPEED);
        if (status == Z_MEM_ERROR) throw std::bad_alloc();
        if (status != Z_OK) throw std::runtime_error("Failed to compress native BOW payload");
        out.resize(12 + bytes);
        return out;
    }
#endif
    auto settings = lodepng_default_compress_settings;
    unsigned char* output = nullptr;
    std::size_t comp_size = 0;
    const unsigned err = lodepng_zlib_compress(
        &output,
        &comp_size,
        reinterpret_cast<const unsigned char*>(raw.data()),
        raw.size(),
        &settings);
    const std::unique_ptr<unsigned char, decltype(&std::free)> owner(output, &std::free);
    if (err == 83) {
        throw std::bad_alloc();
    }
    if (err != 0) {
        throw std::runtime_error("Failed to compress native BOW payload");
    }
    std::string out;
    out.reserve(12 + comp_size);
    out.append(magic.data(), 4);
    append_u32_le(out, kBowVersion);
    append_u32_le(out, static_cast<std::uint32_t>(raw.size()));
    out.append(reinterpret_cast<const char*>(output), comp_size);
    return out;
}

class SectionReader {
public:
    explicit SectionReader(const BowSaveSection& section)
        : payload_(section.payload), subframe_count_(section.subframes.size()) {
        for (const auto& sf : section.subframes) {
            auto& tag_map = subframes_[sf.rel_offset];
            for (const auto& [tag_id, rel_tag_off] : sf.tags) {
                tag_map[tag_id] = rel_tag_off;
            }
        }
    }

    std::size_t remaining() const noexcept {
        return pos_ <= payload_.size() ? payload_.size() - pos_ : 0u;
    }

    std::size_t subframe_count() const noexcept {
        return subframe_count_;
    }

    bool can_read_items(std::uint32_t count, std::size_t min_item_bytes) const noexcept {
        if (count > kMaxBowElements) {
            return false;
        }
        if (min_item_bytes == 0) {
            return true;
        }
        return static_cast<std::size_t>(count) <= remaining() / min_item_bytes;
    }

    bool push_frame() {
        const auto it = subframes_.find(static_cast<std::uint32_t>(pos_));
        if (it == subframes_.end()) {
            return false;
        }
        stack_.push_back(&it->second);
        return true;
    }

    void pop_frame() {
        if (!stack_.empty()) {
            stack_.pop_back();
        }
    }

    bool seek_tag(std::uint32_t tag_id) {
        if (stack_.empty() || stack_.back() == nullptr) {
            return false;
        }
        const auto& tag_map = *stack_.back();
        const auto it = tag_map.find(tag_id);
        if (it == tag_map.end()) {
            return false;
        }
        if (it->second > payload_.size()) {
            return false;
        }
        pos_ = it->second;
        return true;
    }

    bool read_u8(std::uint8_t& out) {
        if (pos_ + 1 > payload_.size()) {
            return false;
        }
        out = static_cast<std::uint8_t>(static_cast<unsigned char>(payload_[pos_]));
        pos_ += 1;
        return true;
    }

    bool read_u32(std::uint32_t& out) {
        if (pos_ + 4 > payload_.size()) {
            return false;
        }
        out = read_u32_le(payload_, pos_);
        pos_ += 4;
        return true;
    }

    bool read_i32(std::int32_t& out) {
        if (pos_ + 4 > payload_.size()) {
            return false;
        }
        out = read_i32_le(payload_, pos_);
        pos_ += 4;
        return true;
    }

    bool read_string(std::string& out) {
        std::uint32_t len = 0;
        if (!read_u32(len) || len > remaining()) {
            return false;
        }
        out.assign(payload_.data() + pos_, len);
        pos_ += len;
        return true;
    }

    enum class BlockTail { indexed_boundary, next_raw_value };

    bool read_block(ScriptTag& out, BlockTail tail = BlockTail::indexed_boundary) {
        if (!push_frame()) {
            return false;
        }
        out = ScriptTag{};
        out.line = -1;
        const auto& fields = *stack_.back();
        const auto marker_field = fields.find(1);
        std::size_t fields_end = pos_;
        bool overlaps_marker = false;
        // Only older indexed blocks carry this discriminator. It can precede the
        // other fields physically even though Rev3294 reads it last.
        const auto record_field_end = [&](std::uint32_t id) {
            if (marker_field == fields.end()) return;
            fields_end = std::max(fields_end, pos_);
            const auto offset = fields.find(id)->second;
            overlaps_marker |= offset <= marker_field->second && marker_field->second < pos_;
        };
        if (seek_tag(2)) {
            if (!read_i32(out.line)) {
                pop_frame();
                return false;
            }
            record_field_end(2);
        }
        if (seek_tag(3)) {
            if (!read_string(out.name)) {
                pop_frame();
                return false;
            }
            record_field_end(3);
        }
        if (seek_tag(4)) {
            std::uint32_t attr_count = 0;
            if (!read_u32(attr_count) || !can_read_items(attr_count, 8u)) {
                pop_frame();
                return false;
            }
            for (std::uint32_t i = 0; i < attr_count; ++i) {
                std::string key;
                std::string val;
                if (!read_string(key) || !read_string(val)) {
                    pop_frame();
                    return false;
                }
                out.parameters.emplace(std::move(key), std::move(val));
            }
            record_field_end(4);
        }
        if (marker_field != fields.end()) {
            const std::size_t marker_start = marker_field->second;
            std::int32_t marker = 0;
            if (!seek_tag(1) || !read_i32(marker) || overlaps_marker) {
                pop_frame();
                return false;
            }
            // An interior marker must occupy exactly the bytes up to the next
            // tagged member. A trailing one is followed by another indexed
            // object/member, a section end, or a caller-owned raw count/key.
            std::size_t next_offset = payload_.size();
            bool following_member = false;
            for (const auto& [id, offset] : fields) {
                if (id != 1 && offset >= marker_start) {
                    following_member = true;
                    next_offset = std::min<std::size_t>(next_offset, offset);
                }
            }
            if (following_member ? pos_ != next_offset
                : tail == BlockTail::indexed_boundary && !at_indexed_boundary()) {
                pop_frame();
                return false;
            }
            pos_ = std::max(pos_, fields_end);
            if (marker == 0) {
                out.parameters["data"] = std::move(out.name);
                out.name = "print";
            }
        }
        pop_frame();
        return true;
    }

    bool read_caret(BowCaretSnapshot& out) {
        if (!push_frame()) {
            return false;
        }
        out = BowCaretSnapshot{};
        if (seek_tag(1) && !read_i32(out.field1)) {
            pop_frame();
            return false;
        }
        if (seek_tag(2) && !read_i32(out.already_read)) {
            pop_frame();
            return false;
        }
        if (seek_tag(3) && !read_string(out.path)) {
            pop_frame();
            return false;
        }
        if (seek_tag(4) && !read_i32(out.block_index)) {
            pop_frame();
            return false;
        }
        if (seek_tag(5)) {
            std::uint32_t deadline = 0;
            if (!read_u32(deadline)) {
                pop_frame();
                return false;
            }
            out.deadline = deadline;
        }
        if (seek_tag(6)) {
            std::uint32_t mb_count = 0;
            if (!read_u32(mb_count) || !can_read_items(mb_count, 12u) || mb_count > subframe_count_) {
                pop_frame();
                return false;
            }
            out.macro_blocks.resize(mb_count);
            for (std::uint32_t i = 0; i < mb_count; ++i) {
                if (!read_block(out.macro_blocks[i])) {
                    pop_frame();
                    return false;
                }
            }
        }
        if (seek_tag(7) && !read_i32(out.macro_block_index)) {
            pop_frame();
            return false;
        }
        if (seek_tag(8) && !read_block(out.block)) {
            pop_frame();
            return false;
        }
        pop_frame();
        return true;
    }

private:
    bool at_indexed_boundary() const {
        if (pos_ == payload_.size() || subframes_.count(static_cast<std::uint32_t>(pos_))) return true;
        for (const auto* ancestor : stack_) {
            for (const auto& field : *ancestor)
                if (field.second == pos_) return true;
        }
        return false;
    }

    std::string_view payload_;
    std::size_t pos_ = 0;
    std::size_t subframe_count_ = 0;
    std::unordered_map<std::uint32_t, std::unordered_map<std::uint32_t, std::uint32_t>> subframes_;
    std::vector<const std::unordered_map<std::uint32_t, std::uint32_t>*> stack_;
};

class SectionWriter {
public:
    explicit SectionWriter(std::uint32_t root_tag) {
        section_.tag = root_tag;
    }

    void push_frame() {
        stack_.push_back(BowSubframe{static_cast<std::uint32_t>(section_.payload.size()), {}});
    }

    void begin_tag(std::uint32_t tag_id) {
        if (!stack_.empty()) {
            stack_.back().tags.emplace_back(tag_id, static_cast<std::uint32_t>(section_.payload.size()));
        }
    }

    void pop_frame() {
        if (!stack_.empty()) {
            section_.subframes.push_back(std::move(stack_.back()));
            stack_.pop_back();
        }
    }

    void write_u8(std::uint8_t value) { append_u8(section_.payload, value); }
    void write_u32(std::uint32_t value) { append_u32_le(section_.payload, value); }
    void write_i32(std::int32_t value) { append_i32_le(section_.payload, value); }
    void write_string(std::string_view value) { append_string(section_.payload, value); }

    void write_block(const ScriptTag& block) {
        push_frame();
        // Rev3294 writes fields 2–4. On import its optional i32 field 1
        // identifies text blocks when zero.
        begin_tag(2);
        write_i32(block.line < 0 ? 0 : block.line);
        begin_tag(3);
        write_string(block.name);
        begin_tag(4);
        write_u32(static_cast<std::uint32_t>(block.parameters.size()));
        for (const auto& [k, v] : block.parameters) {
            write_string(k);
            write_string(v);
        }
        pop_frame();
    }

    void write_caret(const BowCaretSnapshot& caret) {
        push_frame();
        begin_tag(1);
        write_i32(caret.field1);
        begin_tag(2);
        write_i32(caret.already_read);
        begin_tag(3);
        write_string(caret.path);
        begin_tag(4);
        write_i32(caret.block_index);
        begin_tag(6);
        write_u32(static_cast<std::uint32_t>(caret.macro_blocks.size()));
        for (const auto& mb : caret.macro_blocks) {
            write_block(mb);
        }
        if (caret.macro_block_index >= 0) {
            begin_tag(7);
            write_i32(caret.macro_block_index);
        }
        begin_tag(8);
        write_block(caret.block);
        pop_frame();
    }

    BowSaveSection finish() { return std::move(section_); }

private:
    BowSaveSection section_;
    std::vector<BowSubframe> stack_;
};

}  // namespace

const BowSaveSection* BowSaveArchive::find_section(std::uint32_t tag) const noexcept {
    for (const auto& sec : sections) {
        if (sec.tag == tag) {
            return &sec;
        }
    }
    return nullptr;
}

BowSaveSection* BowSaveArchive::find_section_mut(std::uint32_t tag) noexcept {
    for (auto& sec : sections) {
        if (sec.tag == tag) {
            return &sec;
        }
    }
    return nullptr;
}

void BowSaveArchive::set_section(BowSaveSection section) {
    if (auto* existing = find_section_mut(section.tag)) {
        *existing = std::move(section);
        return;
    }
    sections.push_back(std::move(section));
}

bool is_native_bow_magic(std::string_view bytes, std::string_view expected_magic) noexcept {
    if (bytes.size() < 16 || expected_magic.size() != 4) {
        return false;
    }
    if (bytes.substr(0, 4) != expected_magic) {
        return false;
    }
    const auto version = read_u32_le(bytes, 4);
    const auto usize = read_u32_le(bytes, 8);
    return version == kBowVersion && usize >= 8 && usize <= kMaxBowUncompressedBytes;
}

BowSaveArchive decode_bow_archive(
    std::string_view bytes,
    std::string_view expected_magic) {
    const std::string raw = decompress_bow_body(bytes, expected_magic);
    if (raw.size() < 8) {
        throw std::invalid_argument("Native BOW stream is too short");
    }
    const std::uint32_t tail_off = read_u32_le(raw, raw.size() - 4);
    if (tail_off + 4 > raw.size()) {
        throw std::invalid_argument("Native BOW frame table offset out of bounds");
    }
    std::size_t pos = tail_off;
    if (pos + 4 > raw.size() - 4) {
        throw std::invalid_argument("Native BOW frame count truncated");
    }
    const std::uint32_t frame_count = read_u32_le(raw, pos);
    pos += 4;
    const std::size_t remaining_table_bytes = (raw.size() - 4) - pos;
    if (frame_count == 0 || frame_count > kMaxBowElements ||
        static_cast<std::size_t>(frame_count) > remaining_table_bytes / 8u) {
        throw std::invalid_argument("Native BOW archive has invalid frame count");
    }

    struct RawFrame {
        std::uint32_t offset = 0;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> tags;
    };
    std::vector<RawFrame> frames;
    frames.reserve(frame_count);
    for (std::uint32_t i = 0; i < frame_count; ++i) {
        if (pos + 8 > raw.size() - 4) {
            throw std::invalid_argument("Native BOW frame header truncated");
        }
        RawFrame frame;
        frame.offset = read_u32_le(raw, pos);
        const std::uint32_t tag_count = read_u32_le(raw, pos + 4);
        pos += 8;
        if (frame.offset > tail_off)
            throw std::invalid_argument("Native BOW frame offset out of bounds");
        if (tag_count > kMaxBowElements ||
            static_cast<std::size_t>(tag_count) > ((raw.size() - 4) - pos) / 8u) {
            throw std::invalid_argument("Native BOW frame tags truncated");
        }
        frame.tags.reserve(tag_count);
        std::set<std::uint32_t> tag_ids;
        for (std::uint32_t j = 0; j < tag_count; ++j) {
            const std::uint32_t tag_id = read_u32_le(raw, pos);
            const std::uint32_t tag_off = read_u32_le(raw, pos + 4);
            pos += 8;
            if (tag_off > tail_off) {
                throw std::invalid_argument("Native BOW tag offset out of bounds");
            }
            if (!tag_ids.insert(tag_id).second)
                throw std::invalid_argument("Native BOW frame has duplicate tag");
            frame.tags.emplace_back(tag_id, tag_off);
        }
        frames.push_back(std::move(frame));
    }
    if (pos != raw.size() - 4)
        throw std::invalid_argument("Native BOW frame table has trailing bytes");

    const RawFrame& root_frame = frames.back();
    auto sorted_root = root_frame.tags;
    std::sort(sorted_root.begin(), sorted_root.end(), [](const auto& a, const auto& b) {
        return a.second < b.second;
    });

    BowSaveArchive archive;
    archive.magic = std::string(expected_magic);
    archive.version = kBowVersion;
    archive.sections.reserve(sorted_root.size());

    for (std::size_t i = 0; i < sorted_root.size(); ++i) {
        const std::uint32_t tag_id = sorted_root[i].first;
        const std::uint32_t start = sorted_root[i].second;
        const std::uint32_t end = (i + 1 < sorted_root.size()) ? sorted_root[i + 1].second : tail_off;
        if (start > end || end > tail_off) {
            throw std::invalid_argument("Invalid native BOW root section bounds");
        }
        BowSaveSection sec;
        sec.tag = tag_id;
        sec.payload.assign(raw.data() + start, end - start);
        for (std::size_t fi = 0; fi + 1 < frames.size(); ++fi) {
            const auto& f = frames[fi];
            if (f.offset >= start && f.offset < end) {
                BowSubframe sf;
                sf.rel_offset = f.offset - start;
                sf.tags.reserve(f.tags.size());
                for (const auto& [ct, coff] : f.tags) {
                    if (coff < start || coff > end) {
                        throw std::invalid_argument("Native BOW subframe tag out of section bounds");
                    }
                    sf.tags.emplace_back(ct, coff - start);
                }
                sec.subframes.push_back(std::move(sf));
            }
        }
        archive.sections.push_back(std::move(sec));
    }

    return archive;
}

std::string encode_bow_archive(const BowSaveArchive& archive) {
    std::string raw;
    raw.reserve(256 * 1024);

    struct OutFrame {
        std::uint32_t offset = 0;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> tags;
    };
    std::vector<OutFrame> frames;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> root_tags;
    root_tags.reserve(archive.sections.size());

    const auto append_section = [&](const BowSaveSection& sec) {
        const std::uint32_t base = static_cast<std::uint32_t>(raw.size());
        root_tags.emplace_back(sec.tag, base);
        for (const auto& sf : sec.subframes) {
            OutFrame out_sf;
            out_sf.offset = base + sf.rel_offset;
            out_sf.tags.reserve(sf.tags.size());
            for (const auto& [ct, coff] : sf.tags) {
                out_sf.tags.emplace_back(ct, base + coff);
            }
            frames.push_back(std::move(out_sf));
        }
        raw.append(sec.payload);
    };

    // The Windows Rev3139 reader consumes the optional default sound block
    // after its presence byte. A trailing tag 29 leaves the variables unread.
    const auto* default_sound = archive.magic == "BOWS" && archive.find_section(28)
        ? archive.find_section(29) : nullptr;
    for (const auto& sec : archive.sections) {
        if (&sec == default_sound) continue;
        append_section(sec);
        if (default_sound && sec.tag == 28) append_section(*default_sound);
    }

    frames.push_back(OutFrame{0u, std::move(root_tags)});
    const std::uint32_t tail_off = static_cast<std::uint32_t>(raw.size());
    append_u32_le(raw, static_cast<std::uint32_t>(frames.size()));
    for (const auto& f : frames) {
        append_u32_le(raw, f.offset);
        append_u32_le(raw, static_cast<std::uint32_t>(f.tags.size()));
        for (const auto& [ct, coff] : f.tags) {
            append_u32_le(raw, ct);
            append_u32_le(raw, coff);
        }
    }
    append_u32_le(raw, tail_off);
    return compress_bow_body(archive.magic, raw);
}

ScriptTag decode_bow_block_section(const BowSaveSection& section) {
    SectionReader reader(section);
    ScriptTag block;
    if (!reader.read_block(block))
        throw std::invalid_argument("Failed to read BOW command block");
    return block;
}

BowSaveSection encode_bow_block_section(std::uint32_t tag, const ScriptTag& block) {
    SectionWriter w(tag);
    w.write_block(block);
    return w.finish();
}

namespace {

BowSaveSection encode_bow_default_message_layer_state_section(std::uint32_t tag) {
    constexpr std::uint32_t kFloatOne = 0x3f800000u;   // 1.0f
    constexpr std::uint32_t kFloat640 = 0x44200000u;   // 640.0f
    constexpr std::uint32_t kFloat480 = 0x43f00000u;   // 480.0f
    SectionWriter w(tag);
    w.push_frame();
    w.begin_tag(35); w.write_u32(2u);
    w.begin_tag(3);  w.write_u32(0u);
    w.begin_tag(4);  w.write_u32(0u);
    w.begin_tag(5);  w.write_u32(kFloat640);
    w.begin_tag(6);  w.write_u32(kFloat480);
    w.begin_tag(10); w.write_u32(kFloatOne);
    w.begin_tag(7);  w.write_u32(0u);
    w.begin_tag(8);  w.write_u32(0u);
    w.begin_tag(9);  w.write_u8(1u);
    w.begin_tag(11); w.write_u32(kFloatOne);
    w.begin_tag(12); w.write_u32(kFloatOne);
    w.begin_tag(13); w.write_u32(0u);
    w.begin_tag(14); w.write_u32(0u);
    w.begin_tag(15); w.write_u8(1u);
    w.begin_tag(16); w.write_u32(kFloatOne);
    w.begin_tag(17); w.write_u32(kFloatOne);
    w.begin_tag(18); w.write_u32(kFloatOne);
    w.begin_tag(19); w.write_u32(0u);
    w.begin_tag(1);  w.write_string("");
    w.begin_tag(2);  w.write_string("");
    w.begin_tag(20); w.write_u32(24u);
    w.begin_tag(37); w.write_u32(0u);
    w.begin_tag(38); w.write_u32(0u);
    w.begin_tag(21); w.write_u32(8u);
    w.begin_tag(39); w.write_u32(0u);
    w.begin_tag(40); w.write_u32(0u);
    w.begin_tag(22); w.write_u32(0u);
    w.begin_tag(23); w.write_u32(0u);
    w.begin_tag(24); w.write_u32(0u);
    w.begin_tag(33); w.write_u32(0u);
    w.begin_tag(34); w.write_u32(0u);
    w.begin_tag(25); w.write_u32(0x00ffffffu);
    w.begin_tag(26); w.write_u32(0u);
    w.begin_tag(27); w.write_u32(0u);
    w.begin_tag(28); w.write_u32(0u);
    w.begin_tag(29); w.write_u32(0u);
    w.begin_tag(30); w.write_u8(0u);
    w.begin_tag(31); w.write_u8(1u);
    w.begin_tag(36); w.write_u32(0u);
    w.pop_frame();
    return w.finish();
}

BowSaveSection encode_bow_default_tag31_section() {
    SectionWriter w(31);
    w.push_frame();
    w.begin_tag(7); w.write_i32(0);
    w.begin_tag(1); w.write_i32(0);
    w.begin_tag(2); w.write_i32(0);
    w.begin_tag(3); w.write_i32(0);
    w.begin_tag(4); w.write_i32(0);
    w.begin_tag(5); w.write_i32(0);
    w.begin_tag(6); w.write_i32(0);
    w.pop_frame();
    return w.finish();
}

}  // namespace

BowSaveArchive make_default_bows_archive() {
    BowSaveArchive archive;
    archive.magic = "BOWS";
    archive.version = kBowVersion;
    archive.sections.reserve(75);

    const ScriptTag empty_block{};

    archive.sections.push_back(encode_bow_u8_section(1, 0));
    archive.sections.push_back(encode_bow_u8_section(72, 0));
    archive.sections.push_back(encode_bow_i32_section(19, 0));
    archive.sections.push_back(encode_bow_u8_section(2, 0));
    archive.sections.push_back(encode_bow_u8_section(73, 0));
    archive.sections.push_back(encode_bow_u8_section(74, 0));
    archive.sections.push_back(encode_bow_string_vec_section(36, {}));
    archive.sections.push_back(encode_bow_u8_section(71, 1));
    archive.sections.push_back(encode_bow_caret_section(3, BowCaretSnapshot{}));
    archive.sections.push_back(encode_bow_caret_vec_section(4, {}));
    archive.sections.push_back(encode_bow_u8_section(6, 0));
    archive.sections.push_back(encode_bow_string_section(51, ""));
    archive.sections.push_back(encode_bow_u8_section(7, 0));
    archive.sections.push_back(encode_bow_i32_section(8, 0));
    archive.sections.push_back(encode_bow_i32_section(5, 0));
    archive.sections.push_back(encode_bow_i32_section(9, 0));
    archive.sections.push_back(encode_bow_i32_section(39, 0));
    archive.sections.push_back(encode_bow_u8_section(57, 0));
    archive.sections.push_back(encode_bow_u8_section(58, 1));
    archive.sections.push_back(encode_bow_string_vec_section(35, {""}));
    archive.sections.push_back(encode_bow_u8_section(68, 1));
    archive.sections.push_back(encode_bow_string_section(81, ""));
    archive.sections.push_back(encode_bow_i32_section(82, 0));
    archive.sections.push_back(encode_bow_string_section(11, ""));
    archive.sections.push_back(encode_bow_string_vec_section(12, {""}));
    archive.sections.push_back(encode_bow_default_message_layer_state_section(63));
    archive.sections.push_back(encode_bow_i32_section(13, 0));
    archive.sections.push_back(encode_bow_i32_section(14, 0));
    archive.sections.push_back(encode_bow_i32_section(59, 0));
    archive.sections.push_back(encode_bow_i32_section(60, 0));
    archive.sections.push_back(encode_bow_u8_section(15, 0));
    archive.sections.push_back(encode_bow_i32_section(16, 0));
    archive.sections.push_back(encode_bow_string_section(62, ""));
    archive.sections.push_back(encode_bow_u8_section(52, 0));
    archive.sections.push_back(encode_bow_u8_section(61, 1));
    archive.sections.push_back(encode_bow_u8_section(17, 0));
    archive.sections.push_back(encode_bow_i32_section(37, 0));
    archive.sections.push_back(encode_bow_i32_section(20, 0));
    archive.sections.push_back(encode_bow_i32_section(18, 0));
    archive.sections.push_back(encode_bow_i32_section(79, 5000));
    archive.sections.push_back(encode_bow_map_i32_block_section(56, {}));
    archive.sections.push_back(encode_bow_map_i32_block_section(78, {}));
    archive.sections.push_back(encode_bow_block_section(40, empty_block));
    archive.sections.push_back(encode_bow_block_section(41, empty_block));
    archive.sections.push_back(encode_bow_block_section(42, empty_block));
    archive.sections.push_back(encode_bow_block_section(43, empty_block));
    archive.sections.push_back(encode_bow_block_section(44, empty_block));
    archive.sections.push_back(encode_bow_block_section(45, empty_block));
    archive.sections.push_back(encode_bow_block_section(46, empty_block));
    archive.sections.push_back(encode_bow_block_section(47, empty_block));
    archive.sections.push_back(encode_bow_block_section(48, empty_block));
    archive.sections.push_back(encode_bow_block_section(49, empty_block));
    archive.sections.push_back(encode_bow_i32_section(83, 0));
    archive.sections.push_back(encode_bow_block_section(77, empty_block));
    archive.sections.push_back(encode_bow_block_section(33, empty_block));
    archive.sections.push_back(encode_bow_string_section(34, ""));
    archive.sections.push_back(encode_bow_string_section(38, ""));
    archive.sections.push_back(encode_bow_string_section(50, ""));
    archive.sections.push_back(encode_bow_string_section(69, ""));
    archive.sections.push_back(encode_bow_string_section(70, ""));
    archive.sections.push_back(encode_bow_i32_section(84, 0));
    archive.sections.push_back(encode_bow_string_section(80, ""));
    archive.sections.push_back(encode_bow_map_string_block_vec_section(24, {}));
    archive.sections.push_back(encode_bow_i32_section(25, 0));
    archive.sections.push_back(encode_bow_i32_section(66, 0));
    archive.sections.push_back(encode_bow_i32_section(67, 0));
    archive.sections.push_back(encode_bow_map_string_block_section(75, {}));
    archive.sections.push_back(encode_bow_map_string_block_section(76, {}));
    archive.sections.push_back(encode_bow_map_string_block_vec_section(26, {}));
    archive.sections.push_back(encode_bow_map_string_block_section(53, {}));
    archive.sections.push_back(encode_bow_u8_section(28, 0));
    archive.sections.push_back(encode_bow_key_config_section(65, {}));
    archive.sections.push_back(encode_bow_variables_section(30, BowVariablesSnapshot{}));
    archive.sections.push_back(encode_bow_string_vec_section(64, {}));
    archive.sections.push_back(encode_bow_default_tag31_section());
    return archive;
}

void decode_bowg_global_data(
    std::string_view bytes,
    VariableStore& variables,
    ReadTracking& reads,
    ReadTracking::History* full_history_out) {
    const auto archive = decode_bow_archive(bytes, "BOWG");
    VariableState staged_vars;
    ReadTracking::History full_history;
    if (const auto* sec1 = archive.find_section(1)) {
        SectionReader reader(*sec1);
        std::uint32_t file_count = 0;
        if (!reader.read_u32(file_count) || !reader.can_read_items(file_count, 8u)) {
            throw std::invalid_argument("Corrupt BOWG read-tracking table");
        }
        for (std::uint32_t i = 0; i < file_count; ++i) {
            std::string path;
            std::uint32_t block_count = 0;
            if (!reader.read_string(path) || !reader.read_u32(block_count) ||
                !reader.can_read_items(block_count, 4u)) {
                throw std::invalid_argument("Corrupt BOWG read-tracking entry");
            }
            std::set<std::int32_t> marks;
            for (std::uint32_t j = 0; j < block_count; ++j) {
                std::int32_t block_index = 0;
                if (!reader.read_i32(block_index)) {
                    throw std::invalid_argument("Corrupt BOWG read-tracking block index");
                }
                marks.insert(block_index);
            }
            full_history[path] = std::move(marks);
        }
    }
    if (const auto* sec2 = archive.find_section(2)) {
        SectionReader reader(*sec2);
        std::uint32_t var_count = 0;
        if (!reader.read_u32(var_count) || !reader.can_read_items(var_count, 8u)) {
            throw std::invalid_argument("Corrupt BOWG global variables table");
        }
        for (std::uint32_t i = 0; i < var_count; ++i) {
            std::string key;
            std::string val;
            if (!reader.read_string(key) || !reader.read_string(val)) {
                throw std::invalid_argument("Corrupt BOWG global variable entry");
            }
            if (key.compare(0, 2, "g.") == 0) {
                staged_vars.entries.emplace(std::move(key), ScriptValue{std::move(val)});
            }
        }
    }
    VariableStore next_variables = variables;
    next_variables.merge_main_text(staged_vars);
    ReadTracking next_reads(reads.limits(), reads.identifier_policy());
    next_reads.restore_snapshot(reads.snapshot());

    // Populate ReadTracking within its configured limits.
    ReadTracking::History bounded = next_reads.history();
    std::size_t total_entries = 0;
    std::size_t total_bytes = 0;
    for (const auto& [f, m] : bounded) {
        total_entries += m.size();
        total_bytes += f.size() + m.size() * sizeof(std::int32_t);
    }
    const auto& lim = reads.limits();
    for (const auto& [path, marks] : full_history) {
        if (path.empty() || path.size() > ReadTracking::maximum_file_bytes) {
            continue;
        }
        if (!detail::valid_script_text(path, ReadTracking::maximum_file_bytes, IdentifierPolicy::bounded_bytes))
            throw std::invalid_argument("BOWG read-tracking path contains an ASCII control");
        // Older native saves may store a legacy charset. Keep those bytes
        // for export without manufacturing a current scheduler identity.
        if (!detail::valid_script_text(path, ReadTracking::maximum_file_bytes, IdentifierPolicy::strict_utf8))
            continue;
        const bool exists = bounded.find(path) != bounded.end();
        if (!exists && bounded.size() >= lim.files) {
            continue;
        }
        const std::size_t path_overhead = exists ? 0u : path.size();
        if (path_overhead > lim.bytes - total_bytes) {
            continue;
        }
        auto& dst = bounded[path];
        total_bytes += path_overhead;
        for (const auto idx : marks) {
            if (idx < 0 || idx >= ReadTracking::maximum_block_count) {
                continue;
            }
            if (dst.find(idx) != dst.end()) {
                continue;
            }
            if (total_entries + 1 > lim.entries ||
                total_bytes + sizeof(std::int32_t) > lim.bytes) {
                break;
            }
            dst.insert(idx);
            ++total_entries;
            total_bytes += sizeof(std::int32_t);
        }
        if (dst.empty() && !exists) {
            bounded.erase(path);
            total_bytes -= path_overhead;
        }
    }
    next_reads.restore_history(std::move(bounded));
    variables = std::move(next_variables);
    reads.swap(next_reads);
    if (full_history_out != nullptr) full_history_out->swap(full_history);
}

std::string encode_bowg_global_data(
    const VariableStore& variables,
    const ReadTracking& reads,
    const ReadTracking::History* baseline_history) {
    BowSaveArchive archive;
    archive.magic = "BOWG";
    archive.version = kBowVersion;

    {
        SectionWriter w(1);
        ReadTracking::History merged;
        if (baseline_history != nullptr) {
            merged = *baseline_history;
        }
        for (const auto& [path, blocks] : reads.history()) {
            auto& dst = merged[path];
            dst.insert(blocks.begin(), blocks.end());
        }
        w.write_u32(static_cast<std::uint32_t>(merged.size()));
        for (const auto& [path, blocks] : merged) {
            w.write_string(path);
            w.write_u32(static_cast<std::uint32_t>(blocks.size()));
            for (const auto block_index : blocks) {
                w.write_i32(block_index);
            }
        }
        archive.sections.push_back(w.finish());
    }
    {
        SectionWriter w(2);
        const auto g_state = variables.export_main("g.");
        w.write_u32(static_cast<std::uint32_t>(g_state.entries.size()));
        for (const auto& [key, val] : g_state.entries) {
            w.write_string(key);
            w.write_string(script_value_text(val));
        }
        archive.sections.push_back(w.finish());
    }
    return encode_bow_archive(archive);
}

void decode_bowx_system_data(
    std::string_view bytes,
    VariableStore& variables) {
    const auto archive = decode_bow_archive(bytes, "BOWX");
    VariableState staged_vars;
    if (const auto* sec1 = archive.find_section(1)) {
        SectionReader reader(*sec1);
        std::uint32_t var_count = 0;
        if (!reader.read_u32(var_count) || !reader.can_read_items(var_count, 8u)) {
            throw std::invalid_argument("Corrupt BOWX system variables table");
        }
        for (std::uint32_t i = 0; i < var_count; ++i) {
            std::string key;
            std::string val;
            if (!reader.read_string(key) || !reader.read_string(val)) {
                throw std::invalid_argument("Corrupt BOWX system variable entry");
            }
            if (key.compare(0, 2, "s.") == 0) {
                staged_vars.entries.emplace(std::move(key), ScriptValue{std::move(val)});
            }
        }
    }
    variables.merge_main_text(staged_vars);
}

std::string encode_bowx_system_data(
    const VariableStore& variables) {
    BowSaveArchive archive;
    archive.magic = "BOWX";
    archive.version = kBowVersion;

    SectionWriter w(1);
    const auto s_state = variables.export_main("s.");
    w.write_u32(static_cast<std::uint32_t>(s_state.entries.size()));
    for (const auto& [key, val] : s_state.entries) {
        w.write_string(key);
        w.write_string(script_value_text(val));
    }
    archive.sections.push_back(w.finish());
    return encode_bow_archive(archive);
}

std::uint8_t decode_bow_u8_section(const BowSaveSection& section) {
    SectionReader r(section);
    std::uint8_t val = 0;
    if (!r.read_u8(val)) {
        throw std::invalid_argument("Failed to read u8 BOW section");
    }
    return val;
}

BowSaveSection encode_bow_u8_section(std::uint32_t tag, std::uint8_t value) {
    SectionWriter w(tag);
    w.write_u8(value);
    return w.finish();
}

std::int32_t decode_bow_i32_section(const BowSaveSection& section) {
    SectionReader r(section);
    std::int32_t val = 0;
    if (!r.read_i32(val)) {
        throw std::invalid_argument("Failed to read i32 BOW section");
    }
    return val;
}

BowSaveSection encode_bow_i32_section(std::uint32_t tag, std::int32_t value) {
    SectionWriter w(tag);
    w.write_i32(value);
    return w.finish();
}

std::string decode_bow_string_section(const BowSaveSection& section) {
    SectionReader r(section);
    std::string val;
    if (!r.read_string(val)) {
        throw std::invalid_argument("Failed to read string BOW section");
    }
    return val;
}

BowSaveSection encode_bow_string_section(std::uint32_t tag, std::string_view value) {
    SectionWriter w(tag);
    w.write_string(value);
    return w.finish();
}

std::vector<std::string> decode_bow_string_vec_section(const BowSaveSection& section) {
    SectionReader r(section);
    std::uint32_t count = 0;
    if (!r.read_u32(count) || !r.can_read_items(count, 4u)) {
        throw std::invalid_argument("Failed to read string vector count");
    }
    std::vector<std::string> out(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        if (!r.read_string(out[i])) {
            throw std::invalid_argument("Failed to read string vector element");
        }
    }
    return out;
}

BowSaveSection encode_bow_string_vec_section(
    std::uint32_t tag,
    const std::vector<std::string>& values) {
    SectionWriter w(tag);
    w.write_u32(static_cast<std::uint32_t>(values.size()));
    for (const auto& v : values) {
        w.write_string(v);
    }
    return w.finish();
}

BowBacklogIcons decode_bow_backlog_icons(const BowSaveSection& section) {
    SectionReader reader(section);
    std::uint32_t count = 0;
    if (!reader.read_u32(count) || !reader.can_read_items(count, 9)
        || count > FontState::maximum_messages || count > reader.subframe_count())
        throw std::invalid_argument("invalid native BOWS backlog icon count");

    BowBacklogIcons icons;
    for (std::uint32_t i = 0; i < count; ++i) {
        std::string name;
        BowBacklogIcon icon;
        std::uint8_t enabled = 0;
        if (!reader.read_string(name) || name.size() > FontState::maximum_message_bytes
            || name.find('\0') != name.npos || !reader.push_frame()
            || !reader.seek_tag(1) || !reader.read_u8(enabled)
            || !reader.seek_tag(2) || !reader.read_string(icon.layer)
            || icon.layer.size() > FontState::maximum_message_bytes
            || icon.layer.find('\0') != icon.layer.npos)
            throw std::invalid_argument("invalid native BOWS backlog icon entry");
        reader.pop_frame();
        icon.enabled = enabled != 0;
        if (!icons.try_emplace(std::move(name), std::move(icon)).second)
            throw std::invalid_argument("duplicate native BOWS backlog icon entry");
    }
    if (reader.remaining() != 0) throw std::invalid_argument("trailing native BOWS backlog icon bytes");
    return icons;
}

BowSaveSection encode_bow_backlog_icons(const BowBacklogIcons& icons) {
    SectionWriter writer(20);
    writer.write_u32(static_cast<std::uint32_t>(icons.size()));
    for (const auto& [name, icon] : icons) {
        writer.write_string(name);
        writer.push_frame();
        writer.begin_tag(1);
        writer.write_u8(icon.enabled);
        writer.begin_tag(2);
        writer.write_string(icon.layer);
        writer.pop_frame();
    }
    return writer.finish();
}

namespace {
BowTextTweenSnapshot read_bow_text_tween(SectionReader& r) {
    if (!r.push_frame()) throw std::invalid_argument("Missing BOW text tween subframe");
    BowTextTweenSnapshot value;
    std::uint32_t version = 0, bits = 0;
    std::uint8_t byte = 0;
    const auto word = [&](std::uint32_t tag, std::uint32_t& out) {
        if (r.seek_tag(tag) && !r.read_u32(out))
            throw std::invalid_argument("Corrupt BOW text tween word");
    };
    const auto flag = [&](std::uint32_t tag, bool& out) {
        if (r.seek_tag(tag)) {
            if (!r.read_u8(byte)) throw std::invalid_argument("Corrupt BOW text tween flag");
            out = byte != 0;
        }
    };
    word(10, version);
    if (r.seek_tag(5) && !r.read_i32(value.property))
        throw std::invalid_argument("Corrupt BOW text tween property");
    flag(8, value.entire);
    if (r.seek_tag(4) && !r.read_i32(value.ease))
        throw std::invalid_argument("Corrupt BOW text tween ease");
    if (r.seek_tag(3)) {
        if (!r.read_u32(bits)) throw std::invalid_argument("Corrupt BOW text tween delta");
        if (version == 0) {
            const auto old = static_cast<std::int32_t>(bits);
            if (value.property == 2) value.delta = static_cast<float>(old) / 255.0f;
            else if (value.property == 3 || value.property == 4) {
                auto fraction = bits & 0xffffu;
                if (static_cast<std::int32_t>(0u - bits) >= 0)
                    fraction = 0u - ((0u - bits) & 0xffffu);
                const auto scaled_fraction = static_cast<std::int32_t>(fraction * 100u) >> 16;
                value.delta = static_cast<float>((old >> 16) * 100 + scaled_fraction) / 100.0f;
            } else value.delta = static_cast<float>(old);
        } else std::memcpy(&value.delta, &bits, sizeof(bits));
    }
    word(7, value.duration);
    word(6, value.delay);
    flag(9, value.random_delay);
    if (r.seek_tag(2) && !r.read_i32(value.repeat))
        throw std::invalid_argument("Corrupt BOW text tween repeat");
    flag(1, value.to_offset);
    r.pop_frame();
    return value;
}

void write_bow_text_tween(SectionWriter& w, const BowTextTweenSnapshot& value) {
    std::uint32_t bits;
    std::memcpy(&bits, &value.delta, sizeof(bits));
    w.push_frame();
    w.begin_tag(10); w.write_u32(1);
    w.begin_tag(5); w.write_i32(value.property);
    w.begin_tag(8); w.write_u8(value.entire);
    w.begin_tag(4); w.write_i32(value.ease);
    w.begin_tag(3); w.write_u32(bits);
    w.begin_tag(7); w.write_u32(value.duration);
    w.begin_tag(6); w.write_u32(value.delay);
    w.begin_tag(9); w.write_u8(value.random_delay);
    w.begin_tag(2); w.write_i32(value.repeat);
    w.begin_tag(1); w.write_u8(value.to_offset);
    w.pop_frame();
}
} // namespace

BowTextTweenMap decode_bow_text_tween_map_section(const BowSaveSection& section) {
    SectionReader r(section);
    std::uint32_t count = 0;
    if (!r.read_u32(count) || !r.can_read_items(count, 8))
        throw std::invalid_argument("Corrupt BOW text tween map count");
    BowTextTweenMap result;
    for (std::uint32_t i = 0; i < count; ++i) {
        std::string name;
        std::uint32_t size = 0;
        if (!r.read_string(name) || !r.read_u32(size) || size > r.subframe_count())
            throw std::invalid_argument("Corrupt BOW text tween vector");
        std::vector<BowTextTweenSnapshot> values;
        values.reserve(size);
        for (std::uint32_t j = 0; j < size; ++j) {
            values.push_back(read_bow_text_tween(r));
        }
        result.emplace(std::move(name), std::move(values));
    }
    return result;
}

BowSaveSection encode_bow_text_tween_map_section(std::uint32_t tag, const BowTextTweenMap& values) {
    SectionWriter w(tag);
    w.write_u32(static_cast<std::uint32_t>(values.size()));
    for (const auto& [name, bank] : values) {
        w.write_string(name);
        w.write_u32(static_cast<std::uint32_t>(bank.size()));
        for (const auto& value : bank) {
            write_bow_text_tween(w, value);
        }
    }
    return w.finish();
}

namespace {
constexpr std::array<unsigned, 36> bow_font_order{
    35, 3, 4, 5, 6, 10, 7, 8, 9, 11, 12, 13, 14, 15, 16, 17, 18, 19,
    20, 37, 38, 21, 39, 40, 22, 23, 24, 33, 34, 25, 26, 27, 28, 29, 30, 31
};

bool bow_font_byte(unsigned tag, std::uint32_t version) {
    return tag == 9 || tag == 15 || tag == 30 || tag == 31
        || (version < 2 && (tag == 20 || tag == 21));
}

std::uint32_t read_bow_count(SectionReader& reader, std::size_t maximum, std::size_t minimum_size,
                            const char* description) {
    std::uint32_t count = 0;
    if (!reader.read_u32(count) || count > maximum || !reader.can_read_items(count, minimum_size))
        throw std::invalid_argument(description);
    return count;
}

BowFontProperty read_bow_font(SectionReader& reader) {
    if (!reader.push_frame()) throw std::invalid_argument("missing native BOWS font property");
    BowFontProperty font;
    std::uint32_t version = 0;
    const auto word = [&](unsigned tag, std::uint32_t& value) {
        if (!reader.read_u32(value)) throw std::invalid_argument("truncated native BOWS font word");
        font.present.set(tag);
        font.words[tag] = value;
    };
    if (reader.seek_tag(35)) word(35, version);
    if (version > 2) throw std::invalid_argument("unsupported native BOWS font property version");
    const auto read_name = [&](unsigned tag, std::string& name) {
        if (!reader.seek_tag(tag)) return;
        if (!reader.read_string(name) || name.size() > FontState::maximum_face_bytes
            || name.find('\0') != name.npos)
            throw std::invalid_argument("invalid native BOWS font name");
        font.present.set(tag);
    };
    const auto field = [&](unsigned tag) {
        if (!reader.seek_tag(tag)) return;
        if (bow_font_byte(tag, version)) {
            std::uint8_t value = 0;
            if (!reader.read_u8(value)) throw std::invalid_argument("truncated native BOWS font byte");
            font.present.set(tag);
            font.words[tag] = value;
        } else word(tag, font.words[tag]);
    };
    // Native property order puts the strings after rotate and overflow last.
    for (unsigned tag : bow_font_order) {
        if (tag == 35) continue;
        field(tag);
        if (tag == 19) {
            read_name(1, font.face);
            read_name(2, font.ruby_face);
        }
    }
    field(36);
    reader.pop_frame();
    return font;
}

void write_bow_font(SectionWriter& writer, const BowFontProperty& value) {
    const auto version = value.words[35];
    writer.push_frame();
    const auto field = [&](unsigned tag) {
        if (!value.present[tag]) return;
        writer.begin_tag(tag);
        if (bow_font_byte(tag, version)) writer.write_u8(static_cast<std::uint8_t>(value.words[tag]));
        else writer.write_u32(value.words[tag]);
    };
    for (unsigned tag : bow_font_order) {
        field(tag);
        if (tag == 19) {
            if (value.present[1]) { writer.begin_tag(1); writer.write_string(value.face); }
            if (value.present[2]) { writer.begin_tag(2); writer.write_string(value.ruby_face); }
        }
    }
    field(36);
    writer.pop_frame();
}

std::vector<BowFontProperty> read_bow_fonts(SectionReader& reader) {
    const auto count = read_bow_count(reader, FontState::maximum_stack, 1, "invalid native BOWS font stack count");
    std::vector<BowFontProperty> fonts;
    fonts.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) fonts.push_back(read_bow_font(reader));
    return fonts;
}

void write_bow_fonts(SectionWriter& writer, const std::vector<BowFontProperty>& fonts) {
    writer.write_u32(static_cast<std::uint32_t>(fonts.size()));
    for (const auto& font : fonts) write_bow_font(writer, font);
}

float bow_float(std::uint32_t bits) noexcept {
    static_assert(sizeof(float) == sizeof(bits));
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

std::uint32_t bow_float_bits(float value) noexcept {
    static_assert(sizeof(float) == sizeof(std::uint32_t));
    std::uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}
} // namespace

BowFontProperty native_bow_font(const FontStyle& style) {
    validate_font_style(style);
    BowFontProperty value;
    value.face = style.face == platform_default_font_face ? std::string{} : style.face;
    value.ruby_face = style.ruby_face == platform_default_font_face ? std::string{} : style.ruby_face;
    for (unsigned tag : bow_font_order) value.present.set(tag);
    for (unsigned tag : {1u, 2u, 36u}) value.present.set(tag);
    auto& words = value.words;
    const auto real = [&](unsigned tag, float field) { words[tag] = bow_float_bits(field); };
    const auto& bounds = style.layout;
    words[35] = 2;
    real(3, static_cast<float>(bounds.left.value_or(0)));
    real(4, static_cast<float>(bounds.top.value_or(0)));
    real(5, static_cast<float>(bounds.width.value_or(640)));
    real(6, static_cast<float>(bounds.height.value_or(480)));
    real(10, 1);
    words[9] = 1;
    real(11, 1);
    real(12, 1);
    words[15] = 1;
    real(16, style.alpha);
    real(17, style.xscale);
    real(18, style.yscale);
    real(19, style.rotate);
    words[20] = style.size;
    words[37] = style.shadow;
    words[38] = style.outline;
    words[21] = bounds.ruby_size.value_or(8);
    words[39] = style.ruby_shadow;
    words[40] = style.ruby_outline;
    real(22, static_cast<float>(bounds.space_top.value_or(0)));
    real(23, static_cast<float>(bounds.space_middle.value_or(0)));
    real(24, static_cast<float>(bounds.space_bottom.value_or(0)));
    real(33, static_cast<float>(bounds.kerning));
    real(34, static_cast<float>(bounds.ruby_kerning));
    words[25] = style.color;
    words[26] = style.shadow_color;
    words[27] = style.outline_color;
    constexpr std::array<std::string_view, 4> align{"left", "center", "right", "equalize"};
    if (bounds.align)
        words[28] = static_cast<std::uint32_t>(std::find(align.begin(), align.end(), *bounds.align) - align.begin());
    words[29] = (style.flags & 3u) << 3u;
    words[30] = style.vertical;
    words[31] = style.hung;
    words[36] = style.overflow;
    return value;
}

std::optional<FontStyle> project_native_bow_font(const BowFontProperty& value) {
    // Binary32 geometry and modern style bits are encoded by CFontProperty v2.
    // Other layouts still round-trip through the native wire owner.
    if (!value.present[35] || value.words[35] != 2) return std::nullopt;
    const auto word = [&](unsigned field, std::uint32_t fallback) {
        return value.present[field] ? value.words[field] : fallback;
    };
    const auto real = [&](unsigned field, float fallback) {
        return value.present[field] ? bow_float(value.words[field]) : fallback;
    };
    if (real(7, 0) != 0 || real(8, 0) != 0 || real(10, 1) != 1
        || real(11, 1) != 1 || real(12, 1) != 1 || real(13, 0) != 0
        || word(9, 1) != 1 || word(14, 0) != 0 || word(15, 1) != 1
        || (word(29, 0) & ~0x18u) != 0)
        return std::nullopt;
    const auto integer = [&](unsigned field, int fallback) -> std::optional<int> {
        const auto value = real(field, static_cast<float>(fallback));
        if (!std::isfinite(value) || std::abs(value) > 1000000 || std::trunc(value) != value)
            return std::nullopt;
        return static_cast<int>(value);
    };
    FontStyle style;
    style.face = value.face;
    style.ruby_face = value.ruby_face;
    style.size = word(20, 24);
    style.shadow = word(37, 0);
    style.outline = word(38, 0);
    style.ruby_shadow = word(39, 0);
    style.ruby_outline = word(40, 0);
    style.color = word(25, 0xffffff);
    style.shadow_color = word(26, 0);
    style.outline_color = word(27, 0);
    style.flags = word(29, 0) >> 3u;
    style.vertical = word(30, 0) != 0;
    style.hung = word(31, 1) != 0;
    style.overflow = word(36, 0);
    style.alpha = real(16, 1);
    style.xscale = real(17, 1);
    style.yscale = real(18, 1);
    style.rotate = real(19, 0);
    auto& layout = style.layout;
    layout.left = integer(3, 0);
    layout.top = integer(4, 0);
    layout.width = integer(5, 640);
    layout.height = integer(6, 480);
    layout.ruby_size = word(21, 8);
    layout.space_top = integer(22, 0);
    layout.space_middle = integer(23, 0);
    layout.space_bottom = integer(24, 0);
    const auto kerning = integer(33, 0);
    const auto ruby_kerning = integer(34, 0);
    if (!layout.left || !layout.top || !layout.width || !layout.height || !layout.space_top
        || !layout.space_middle || !layout.space_bottom || !kerning || !ruby_kerning)
        return std::nullopt;
    layout.kerning = *kerning;
    layout.ruby_kerning = *ruby_kerning;
    constexpr std::array<std::string_view, 4> align{"left", "center", "right", "equalize"};
    const auto alignment = word(28, 0);
    if (alignment >= align.size()) return std::nullopt;
    layout.align = align[alignment];
    try { validate_font_style(style); }
    catch (const std::invalid_argument&) { return std::nullopt; }
    return style;
}


BowFontProperty decode_bow_font_defaults(const BowSaveSection& section) {
    SectionReader reader(section);
    auto result = read_bow_font(reader);
    if (reader.remaining() != 0) throw std::invalid_argument("trailing native BOWS default font bytes");
    return result;
}

BowSaveSection encode_bow_font_defaults(const BowFontProperty& value) {
    SectionWriter writer(63);
    write_bow_font(writer, value);
    return writer.finish();
}

BowFontTable decode_bow_message_fonts(const BowSaveSection& section) {
    SectionReader reader(section);
    const auto count = read_bow_count(reader, FontState::maximum_messages, 8, "invalid native BOWS font map count");
    BowFontTable table;
    for (std::uint32_t i = 0; i < count; ++i) {
        std::string message;
        if (!reader.read_string(message) || message.size() > FontState::maximum_message_bytes
            || message.find('\0') != message.npos)
            throw std::invalid_argument("invalid native BOWS font message");
        auto stack = read_bow_fonts(reader);
        if (!table.try_emplace(std::move(message), std::move(stack)).second)
            throw std::invalid_argument("duplicate native BOWS font message");
    }
    if (reader.remaining() != 0) throw std::invalid_argument("trailing native BOWS font map bytes");
    return table;
}

BowSaveSection encode_bow_message_fonts(const BowFontTable& table) {
    SectionWriter writer(25);
    writer.write_u32(static_cast<std::uint32_t>(table.size()));
    for (const auto& [message, stack] : table) {
        writer.write_string(message);
        write_bow_fonts(writer, stack);
    }
    return writer.finish();
}

BowBacklogData decode_bow_backlog(const BowSaveSection& section) {
    SectionReader reader(section);
    if (!reader.push_frame() || !reader.seek_tag(7))
        throw std::invalid_argument("missing native BOWS backlog pages");
    const auto count = read_bow_count(reader, BacklogStore::maximum_pages, 20, "invalid native BOWS backlog page count");
    BowBacklogData result;
    result.pages.resize(count);
    for (auto& page : result.pages) {
        if (!reader.push_frame()) throw std::invalid_argument("missing native BOWS backlog page");
        for (unsigned field = 0; field < page.rectangle.size(); ++field) {
            std::uint32_t value = 0;
            if (!reader.seek_tag(field) || !reader.read_u32(value))
                throw std::invalid_argument("missing native BOWS backlog rectangle coordinate");
            page.rectangle[field] = bow_float(value);
            if (!std::isfinite(page.rectangle[field]))
                throw std::invalid_argument("non-finite native BOWS backlog rectangle");
        }
        if (!reader.seek_tag(4) || !reader.read_string(page.annotation)
            || page.annotation.size() > BacklogLimits{}.max_annotation_bytes)
            throw std::invalid_argument("invalid native BOWS backlog annotation");
        reader.pop_frame();
    }
    if (!reader.seek_tag(1) || read_bow_count(reader, count, 4, "invalid native BOWS backlog font count") != count)
        throw std::invalid_argument("native BOWS backlog fonts differ from its page count");
    for (auto& page : result.pages) page.fonts = read_bow_fonts(reader);
    if (!reader.seek_tag(2) || read_bow_count(reader, count, 4, "invalid native BOWS backlog block count") != count)
        throw std::invalid_argument("native BOWS backlog blocks differ from its page count");
    for (auto& page : result.pages) {
        const auto size = read_bow_count(reader, BacklogLimits{}.max_tags_per_page, 12, "invalid native BOWS backlog block count");
        page.blocks.resize(size);
        for (auto& block : page.blocks) {
            const bool next_page_count = &block == &page.blocks.back() && &page != &result.pages.back();
            const auto tail = next_page_count ? SectionReader::BlockTail::next_raw_value
                                              : SectionReader::BlockTail::indexed_boundary;
            if (!reader.read_block(block, tail)) throw std::invalid_argument("invalid native BOWS backlog block");
        }
    }
    for (unsigned kind = 0; kind < result.directional.size(); ++kind) {
        if (!reader.seek_tag(kind + 3)) throw std::invalid_argument("missing native BOWS backlog tween bank");
        const auto size = read_bow_count(reader, 8, 1, "invalid native BOWS backlog tween count");
        auto& bank = result.directional[kind];
        bank.reserve(size);
        for (std::uint32_t tween = 0; tween < size; ++tween) bank.push_back(read_bow_text_tween(reader));
    }
    if (reader.remaining() != 0) throw std::invalid_argument("trailing native BOWS backlog bytes");
    reader.pop_frame();
    return result;
}

BowSaveSection encode_bow_backlog(const BowBacklogData& history) {
    SectionWriter writer(31);
    writer.push_frame();
    writer.begin_tag(7);
    writer.write_u32(static_cast<std::uint32_t>(history.pages.size()));
    for (const auto& page : history.pages) {
        writer.push_frame();
        for (unsigned field = 0; field < page.rectangle.size(); ++field) {
            writer.begin_tag(field);
            writer.write_u32(bow_float_bits(page.rectangle[field]));
        }
        writer.begin_tag(4);
        writer.write_string(page.annotation);
        writer.pop_frame();
    }
    writer.begin_tag(1);
    writer.write_u32(static_cast<std::uint32_t>(history.pages.size()));
    for (const auto& page : history.pages) write_bow_fonts(writer, page.fonts);
    writer.begin_tag(2);
    writer.write_u32(static_cast<std::uint32_t>(history.pages.size()));
    for (const auto& page : history.pages) {
        writer.write_u32(static_cast<std::uint32_t>(page.blocks.size()));
        for (const auto& block : page.blocks) writer.write_block(block);
    }
    for (unsigned kind = 0; kind < history.directional.size(); ++kind) {
        writer.begin_tag(kind + 3);
        const auto& bank = history.directional[kind];
        writer.write_u32(static_cast<std::uint32_t>(bank.size()));
        for (const auto& tween : bank) write_bow_text_tween(writer, tween);
    }
    writer.pop_frame();
    return writer.finish();
}


BowCaretSnapshot decode_bow_caret_section(const BowSaveSection& section) {
    SectionReader r(section);
    BowCaretSnapshot caret;
    if (!r.read_caret(caret)) {
        throw std::invalid_argument("Failed to read BOW caret section");
    }
    return caret;
}

BowSaveSection encode_bow_caret_section(std::uint32_t tag, const BowCaretSnapshot& caret) {
    SectionWriter w(tag);
    w.write_caret(caret);
    return w.finish();
}

std::vector<BowCaretSnapshot> decode_bow_caret_vec_section(const BowSaveSection& section) {
    SectionReader r(section);
    std::uint32_t count = 0;
    if (!r.read_u32(count) || !r.can_read_items(count, 20u) || count > r.subframe_count()) {
        throw std::invalid_argument("Failed to read BOW caret vector count");
    }
    std::vector<BowCaretSnapshot> out(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        if (!r.read_caret(out[i])) {
            throw std::invalid_argument("Failed to read BOW caret element");
        }
    }
    return out;
}

BowSaveSection encode_bow_caret_vec_section(
    std::uint32_t tag,
    const std::vector<BowCaretSnapshot>& carets) {
    SectionWriter w(tag);
    w.write_u32(static_cast<std::uint32_t>(carets.size()));
    for (const auto& c : carets) {
        w.write_caret(c);
    }
    return w.finish();
}

std::map<std::string, std::vector<ScriptTag>> decode_bow_map_string_block_vec_section(
    const BowSaveSection& section) {
    SectionReader r(section);
    std::uint32_t count = 0;
    if (!r.read_u32(count) || !r.can_read_items(count, 8u)) {
        throw std::invalid_argument("Failed to read BOW map<string, vector<block>> count");
    }
    std::map<std::string, std::vector<ScriptTag>> out;
    for (std::uint32_t i = 0; i < count; ++i) {
        std::string key;
        std::uint32_t block_count = 0;
        if (!r.read_string(key) || !r.read_u32(block_count) ||
            !r.can_read_items(block_count, 12u) || block_count > r.subframe_count()) {
            throw std::invalid_argument("Failed to read BOW map<string, vector<block>> entry header");
        }
        std::vector<ScriptTag> blocks(block_count);
        for (std::uint32_t j = 0; j < block_count; ++j) {
            const bool next_map_key = j + 1 == block_count && i + 1 < count;
            const auto tail = next_map_key ? SectionReader::BlockTail::next_raw_value
                                           : SectionReader::BlockTail::indexed_boundary;
            if (!r.read_block(blocks[j], tail)) {
                throw std::invalid_argument("Failed to read BOW block in vector");
            }
        }
        out.emplace(std::move(key), std::move(blocks));
    }
    return out;
}

BowSaveSection encode_bow_map_string_block_vec_section(
    std::uint32_t tag,
    const std::map<std::string, std::vector<ScriptTag>>& entries) {
    SectionWriter w(tag);
    w.write_u32(static_cast<std::uint32_t>(entries.size()));
    for (const auto& [key, blocks] : entries) {
        w.write_string(key);
        w.write_u32(static_cast<std::uint32_t>(blocks.size()));
        for (const auto& blk : blocks) {
            w.write_block(blk);
        }
    }
    return w.finish();
}

std::map<std::string, ScriptTag> decode_bow_map_string_block_section(
    const BowSaveSection& section) {
    SectionReader r(section);
    std::uint32_t count = 0;
    if (!r.read_u32(count) || !r.can_read_items(count, 16u) || count > r.subframe_count()) {
        throw std::invalid_argument("Failed to read BOW map<string, block> count");
    }
    std::map<std::string, ScriptTag> out;
    for (std::uint32_t i = 0; i < count; ++i) {
        std::string key;
        ScriptTag blk;
        const auto tail = i + 1 < count ? SectionReader::BlockTail::next_raw_value
                                        : SectionReader::BlockTail::indexed_boundary;
        if (!r.read_string(key) || !r.read_block(blk, tail)) {
            throw std::invalid_argument("Failed to read BOW map<string, block> entry");
        }
        out.emplace(std::move(key), std::move(blk));
    }
    return out;
}

BowSaveSection encode_bow_map_string_block_section(
    std::uint32_t tag,
    const std::map<std::string, ScriptTag>& entries) {
    SectionWriter w(tag);
    w.write_u32(static_cast<std::uint32_t>(entries.size()));
    for (const auto& [key, blk] : entries) {
        w.write_string(key);
        w.write_block(blk);
    }
    return w.finish();
}

std::map<std::int32_t, ScriptTag> decode_bow_map_i32_block_section(
    const BowSaveSection& section) {
    SectionReader r(section);
    std::uint32_t count = 0;
    if (!r.read_u32(count) || !r.can_read_items(count, 16u) || count > r.subframe_count()) {
        throw std::invalid_argument("Failed to read BOW map<i32, block> count");
    }
    std::map<std::int32_t, ScriptTag> out;
    for (std::uint32_t i = 0; i < count; ++i) {
        std::int32_t key = 0;
        ScriptTag blk;
        const auto tail = i + 1 < count ? SectionReader::BlockTail::next_raw_value
                                        : SectionReader::BlockTail::indexed_boundary;
        if (!r.read_i32(key) || !r.read_block(blk, tail)) {
            throw std::invalid_argument("Failed to read BOW map<i32, block> entry");
        }
        out.emplace(key, std::move(blk));
    }
    return out;
}

BowSaveSection encode_bow_map_i32_block_section(
    std::uint32_t tag,
    const std::map<std::int32_t, ScriptTag>& entries) {
    SectionWriter w(tag);
    w.write_u32(static_cast<std::uint32_t>(entries.size()));
    for (const auto& [key, blk] : entries) {
        w.write_i32(key);
        w.write_block(blk);
    }
    return w.finish();
}

BowVariablesSnapshot decode_bow_variables_section(const BowSaveSection& section) {
    SectionReader r(section);
    if (!r.push_frame()) {
        throw std::invalid_argument("Missing BOW variables subframe");
    }
    BowVariablesSnapshot out;
    if (r.seek_tag(1)) {
        if (!r.read_string(out.cset)) {
            r.pop_frame();
            throw std::invalid_argument("Failed to read BOW cset");
        }
    }
    if (r.seek_tag(2)) {
        std::uint32_t count = 0;
        if (!r.read_u32(count) || !r.can_read_items(count, 8u)) {
            r.pop_frame();
            throw std::invalid_argument("Failed to read BOW variables count");
        }
        out.variables.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            std::string k;
            std::string v;
            if (!r.read_string(k) || !r.read_string(v)) {
                r.pop_frame();
                throw std::invalid_argument("Failed to read BOW variable entry");
            }
            out.variables.emplace_back(std::move(k), std::move(v));
        }
    }
    if (r.seek_tag(3)) {
        std::uint32_t scope_count = 0;
        if (!r.read_u32(scope_count) || !r.can_read_items(scope_count, 12u) ||
            scope_count > r.subframe_count()) {
            r.pop_frame();
            throw std::invalid_argument("Failed to read BOW local scopes count");
        }
        out.local_scopes.resize(scope_count);
        for (std::uint32_t s = 0; s < scope_count; ++s) {
            if (!r.push_frame()) {
                r.pop_frame();
                throw std::invalid_argument("Missing BOW local scope subframe");
            }
            for (std::uint32_t t = 1; t <= 3; ++t) {
                if (r.seek_tag(t)) {
                    std::uint32_t cnt = 0;
                    if (!r.read_u32(cnt) || !r.can_read_items(cnt, 8u)) {
                        r.pop_frame();
                        r.pop_frame();
                        throw std::invalid_argument("Corrupt BOW local scope map");
                    }
                    auto& vec = out.local_scopes[s][t - 1];
                    vec.reserve(cnt);
                    for (std::uint32_t j = 0; j < cnt; ++j) {
                        std::string k;
                        std::string v;
                        if (!r.read_string(k) || !r.read_string(v)) {
                            r.pop_frame();
                            r.pop_frame();
                            throw std::invalid_argument("Corrupt BOW local scope entry");
                        }
                        vec.emplace_back(std::move(k), std::move(v));
                    }
                }
            }
            r.pop_frame();
        }
    }
    r.pop_frame();
    return out;
}

BowSaveSection encode_bow_variables_section(
    std::uint32_t tag,
    const BowVariablesSnapshot& snapshot) {
    SectionWriter w(tag);
    w.push_frame();
    w.begin_tag(1);
    w.write_string(snapshot.cset);
    w.begin_tag(2);
    auto sorted_vars = snapshot.variables;
    std::sort(sorted_vars.begin(), sorted_vars.end(), [](const auto& a, const auto& b) {
        return a.first < b.first;
    });
    w.write_u32(static_cast<std::uint32_t>(sorted_vars.size()));
    for (const auto& [k, v] : sorted_vars) {
        w.write_string(k);
        w.write_string(v);
    }
    w.begin_tag(3);
    const std::size_t scope_count = snapshot.local_scopes.empty() ? 2u : snapshot.local_scopes.size();
    w.write_u32(static_cast<std::uint32_t>(scope_count));
    for (std::size_t s = 0; s < scope_count; ++s) {
        w.push_frame();
        for (std::uint32_t t = 1; t <= 3; ++t) {
            w.begin_tag(t);
            if (s < snapshot.local_scopes.size()) {
                const auto& vec = snapshot.local_scopes[s][t - 1];
                w.write_u32(static_cast<std::uint32_t>(vec.size()));
                for (const auto& [k, v] : vec) {
                    w.write_string(k);
                    w.write_string(v);
                }
            } else {
                w.write_u32(0);
            }
        }
        w.pop_frame();
    }
    w.pop_frame();
    return w.finish();
}

std::map<std::int32_t, std::set<std::int32_t>> decode_bow_key_config_section(
    const BowSaveSection& section) {
    SectionReader r(section);
    if (!r.push_frame()) {
        throw std::invalid_argument("Missing BOW key config subframe");
    }
    std::map<std::int32_t, std::set<std::int32_t>> out;
    if (r.seek_tag(1)) {
        std::uint32_t count = 0;
        if (!r.read_u32(count) || !r.can_read_items(count, 8u)) {
            r.pop_frame();
            throw std::invalid_argument("Corrupt BOW key config count");
        }
        for (std::uint32_t i = 0; i < count; ++i) {
            std::int32_t key = 0;
            std::uint32_t set_count = 0;
            if (!r.read_i32(key) || !r.read_u32(set_count) || !r.can_read_items(set_count, 4u)) {
                r.pop_frame();
                throw std::invalid_argument("Corrupt BOW key config entry");
            }
            std::set<std::int32_t> vals;
            for (std::uint32_t j = 0; j < set_count; ++j) {
                std::int32_t v = 0;
                if (!r.read_i32(v)) {
                    r.pop_frame();
                    throw std::invalid_argument("Corrupt BOW key config value");
                }
                vals.insert(v);
            }
            out.emplace(key, std::move(vals));
        }
    }
    r.pop_frame();
    return out;
}

BowSaveSection encode_bow_key_config_section(
    std::uint32_t tag,
    const std::map<std::int32_t, std::set<std::int32_t>>& config) {
    SectionWriter w(tag);
    w.push_frame();
    w.begin_tag(1);
    w.write_u32(static_cast<std::uint32_t>(config.size()));
    for (const auto& [key, vals] : config) {
        w.write_i32(key);
        w.write_u32(static_cast<std::uint32_t>(vals.size()));
        for (const auto v : vals) {
            w.write_i32(v);
        }
    }
    w.pop_frame();
    return w.finish();
}

std::map<std::string, BowGlyphSnapshot> decode_bow_glyph_map_section(
    const BowSaveSection& section) {
    SectionReader r(section);
    std::uint32_t count = 0;
    if (!r.read_u32(count) || !r.can_read_items(count, 8u) || count > r.subframe_count()) {
        throw std::invalid_argument("Failed to read BOW glyph map count");
    }
    std::map<std::string, BowGlyphSnapshot> out;
    for (std::uint32_t i = 0; i < count; ++i) {
        std::string key;
        if (!r.read_string(key) || !r.push_frame()) {
            throw std::invalid_argument("Failed to read BOW glyph map entry header");
        }
        BowGlyphSnapshot g;
        std::uint8_t b = 0;
        if (r.seek_tag(1)) {
            if (!r.read_u8(b)) { r.pop_frame(); throw std::invalid_argument("Corrupt BOW glyph tag 1"); }
            g.enabled = (b != 0);
        }
        if (r.seek_tag(2)) {
            if (!r.read_u8(b)) { r.pop_frame(); throw std::invalid_argument("Corrupt BOW glyph tag 2"); }
            g.rp_enabled = (b != 0);
        }
        if (r.seek_tag(3)) {
            if (!r.read_u8(b)) { r.pop_frame(); throw std::invalid_argument("Corrupt BOW glyph tag 3"); }
            g.homing = (b != 0);
        }
        if (r.seek_tag(4)) {
            if (!r.read_string(g.layer)) { r.pop_frame(); throw std::invalid_argument("Corrupt BOW glyph tag 4"); }
        }
        if (r.seek_tag(5)) {
            if (!r.read_string(g.rp_layer)) { r.pop_frame(); throw std::invalid_argument("Corrupt BOW glyph tag 5"); }
        }
        if (r.seek_tag(6)) {
            if (!r.read_i32(g.left)) { r.pop_frame(); throw std::invalid_argument("Corrupt BOW glyph tag 6"); }
        }
        if (r.seek_tag(7)) {
            if (!r.read_i32(g.top)) { r.pop_frame(); throw std::invalid_argument("Corrupt BOW glyph tag 7"); }
        }
        if (r.seek_tag(8)) {
            if (!r.read_i32(g.rp_left)) { r.pop_frame(); throw std::invalid_argument("Corrupt BOW glyph tag 8"); }
        }
        if (r.seek_tag(9)) {
            if (!r.read_i32(g.rp_top)) { r.pop_frame(); throw std::invalid_argument("Corrupt BOW glyph tag 9"); }
        }
        r.pop_frame();
        out.emplace(std::move(key), std::move(g));
    }
    return out;
}

BowSaveSection encode_bow_glyph_map_section(
    std::uint32_t tag,
    const std::map<std::string, BowGlyphSnapshot>& entries) {
    SectionWriter w(tag);
    w.write_u32(static_cast<std::uint32_t>(entries.size()));
    for (const auto& [key, g] : entries) {
        w.write_string(key);
        w.push_frame();
        w.begin_tag(1); w.write_u8(g.enabled ? 1u : 0u);
        w.begin_tag(2); w.write_u8(g.rp_enabled ? 1u : 0u);
        w.begin_tag(3); w.write_u8(g.homing ? 1u : 0u);
        w.begin_tag(4); w.write_string(g.layer);
        w.begin_tag(5); w.write_string(g.rp_layer);
        w.begin_tag(6); w.write_i32(g.left);
        w.begin_tag(7); w.write_i32(g.top);
        w.begin_tag(8); w.write_i32(g.rp_left);
        w.begin_tag(9); w.write_i32(g.rp_top);
        w.pop_frame();
    }
    return w.finish();
}

}  // namespace selenis
