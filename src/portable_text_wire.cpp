// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/portable_text_wire.hpp"
#include "portable_value_io.hpp"
#include <array>
#include <algorithm>
#include <bitset>
#include <cfenv>
#include <cmath>
#include <stdexcept>
#include <type_traits>

namespace selenis {
namespace {
using portable_detail::ValueReader;
constexpr std::string_view magic{"SELTEXT\0", 8};
constexpr std::size_t header_bytes = 28;
constexpr std::uint32_t wire_version = PortableTextState::current_version;
void invalid(const char* message) { throw std::invalid_argument(message); }
void bound(std::uint64_t value, std::size_t maximum) {
    if (value > maximum) throw std::length_error("portable text wire field/count budget exceeded");
}
struct Charge {
    std::size_t maximum, bytes = 0;
    void add(std::size_t count) {
        if (count > maximum - bytes) throw std::length_error("portable text wire logical budget exceeded");
        bytes += count;
    }
};
void limits_valid(const PortableTextWireLimits& l) {
    const auto& o = l.state.owned;
    if (!l.wire_bytes || l.wire_bytes > PortableTextWireLimits::maximum_wire_bytes
        || !l.state.max_stack || l.state.max_stack > 256 || !l.state.max_stack_bytes || l.state.max_stack_bytes > 65536
        || !o.max_messages || o.max_messages > FontState::maximum_messages || o.max_name_bytes > 256 || o.max_blocks > 1024
        || o.max_glyphs > 2048 || o.max_tweens > 2048 || o.max_atlases > 2048
        || o.max_image_bytes > 128 * 1024 * 1024 || o.max_payload_bytes > 144 * 1024 * 1024)
        invalid("invalid portable text wire/state limits");
}
std::string_view text(ValueReader& in, std::size_t maximum) {
    auto bytes = in.text(maximum);
    if (bytes.find('\0') != bytes.npos) invalid("portable text wire name contains NUL");
    return bytes;
}
void ordered(std::string_view key, std::string_view& previous, bool& first) {
    if (!first && !(previous < key)) invalid("portable text map keys are not strictly ordered");
    first = false; previous = key;
}
double metric(ValueReader& in, bool positive = false, bool nonnegative = false) {
    const auto value = in.real();
    if (!std::isfinite(value) || value < (nonnegative || positive ? 0 : -1000000) || value > 1000000
        || (positive && value == 0)) invalid("invalid portable text wire metric");
    return value;
}
float finite_scalar(ValueReader& in) {
    auto value = in.scalar();
    if (!std::isfinite(value)) invalid("nonfinite portable observed text scalar");
    return value;
}
double opacity(ValueReader& in, bool observed) {
    auto value = in.real();
    if (!std::isfinite(value) || (observed ? !std::isfinite(static_cast<float>(value)) : value < 0 || value > 1))
        invalid("invalid portable text wire opacity");
    return value;
}
template<class W> void closed_link_tag(W& out, const ScriptTag& value) {
    out.text(value.name); out.text(value.source); out.number(static_cast<std::uint32_t>(value.line),4);
    out.number(value.loader_lua_complete,1); out.number(value.event_handler_command,1);
    out.number(static_cast<std::uint32_t>(value.string_charset),4);
    out.number(value.parameters.size(),4);
    for (const auto& entry : value.parameters) { out.text(entry.first); out.text(entry.second); }
}
struct ClosedLinkTagFacts { std::size_t bytes = 0; bool square = true; };
ClosedLinkTagFacts closed_link_tag(ValueReader& in, ScriptTag* out) {
    const auto name = text(in,128), source = text(in,1024);
    const auto line = in.integer(); const auto loader = in.boolean(), handler = in.boolean();
    const auto charset = engine_charset(in.integer());
    if (name != "link" || loader || line < -1 || (handler && (!source.empty() || line != 0)))
        invalid("portable closed Link producer metadata is invalid");
    if (out) { out->name = name; out->source = source; out->line = line;
        out->loader_lua_complete = loader; out->event_handler_command = handler; out->string_charset = charset; }
    ClosedLinkTagFacts facts{name.size() + source.size(),true};
    const auto count = in.number(4); bound(count,128);
    std::string_view previous;
    for (std::uint64_t i = 0; i < count; ++i) {
        const auto key = text(in,128), value = in.text(16 * 1024);
        if (key.empty() || std::any_of(key.begin(),key.end(),[](unsigned char c){ return c < 32 || c == 127; })
            || (i && !(previous < key))) invalid("portable Link parameter keys are not canonical");
        dollar_passes(value); facts.bytes += key.size() + value.size(); bound(facts.bytes,64 * 1024);
        if (key == "type") {
            if (value != "0" && value != "1") invalid("portable Link producer type is unsupported");
            facts.square = value == "0";
        }
        if (out) out->parameters.emplace(std::string(key),std::string(value));
        previous = key;
    }
    return facts;
}
template<class W> void optional_number(W& out, const std::optional<std::uint64_t>& value) {
    out.number(bool(value), 1); if (value) out.number(*value, 8);
}
template<class W> void rect(W& out, const PixelRect& r) {
    for (auto value : {r.x, r.y, r.width, r.height}) out.number(static_cast<std::uint32_t>(value), 4);
}
template<class W> void optional_rect(W& out, const std::optional<PixelRect>& r) {
    out.number(bool(r), 1); if (r) rect(out, *r);
}
PixelRect rect(ValueReader& in) { return {in.integer(), in.integer(), in.integer(), in.integer()}; }
std::optional<PixelRect> optional_rect(ValueReader& in) {
    if (!in.boolean()) return {};
    auto result = rect(in);
    if (result.width < 0 || result.height < 0) invalid("negative portable text clip extent");
    return result;
}
template<class W, class T> void optional32(W& out, const std::optional<T>& value) {
    out.number(bool(value), 1); if (value) out.number(static_cast<std::uint32_t>(*value), 4);
}
std::optional<int> optional_int(ValueReader& in) { if (!in.boolean()) return {}; return in.integer(); }
std::optional<unsigned> optional_unsigned(ValueReader& in) {
    if (!in.boolean()) return {};
    return static_cast<unsigned>(in.number(4));
}
template<class W> void style(W& out, const FontStyle& s, std::uint32_t version) {
    out.text(s.face); out.text(s.ruby_face);
    for (auto n : {s.size,s.shadow,s.outline,s.ruby_shadow,s.ruby_outline}) out.number(n,4);
    out.number(s.hung,1);
    for (auto n : {s.overflow,s.color,s.shadow_color,s.outline_color,s.flags}) out.number(n,4);
    const auto& p = s.layout;
    optional32(out,p.left); optional32(out,p.top); optional32(out,p.width); optional32(out,p.height);
    optional32(out,p.ruby_size); optional32(out,p.space_top); optional32(out,p.space_middle); optional32(out,p.space_bottom);
    out.number(static_cast<std::uint32_t>(p.kerning),4); out.number(static_cast<std::uint32_t>(p.ruby_kerning),4);
    out.number(bool(p.align),1); if (p.align) out.text(*p.align);
    if (version >= 2) {
        for (float v : {s.alpha,s.rotate,s.xscale,s.yscale}) out.scalar(v);
        out.number(s.vertical,1);
    }
}
FontStyle style(ValueReader& in, bool owning, std::size_t& bytes, std::size_t* retained_bytes = nullptr,
                std::string_view* align_view = nullptr, std::uint32_t version = 1) {
    FontStyle s;
    const auto face = text(in,1024), ruby = text(in,1024);
    s.size = static_cast<unsigned>(in.number(4)); s.shadow = static_cast<unsigned>(in.number(4));
    s.outline = static_cast<unsigned>(in.number(4)); s.ruby_shadow = static_cast<unsigned>(in.number(4));
    s.ruby_outline = static_cast<unsigned>(in.number(4)); s.hung = in.boolean();
    s.overflow = static_cast<unsigned>(in.number(4)); s.color = static_cast<std::uint32_t>(in.number(4));
    s.shadow_color = static_cast<std::uint32_t>(in.number(4)); s.outline_color = static_cast<std::uint32_t>(in.number(4));
    s.flags = static_cast<unsigned>(in.number(4));
    auto& p = s.layout;
    p.left = optional_int(in); p.top = optional_int(in); p.width = optional_int(in); p.height = optional_int(in);
    p.ruby_size = optional_unsigned(in); p.space_top = optional_int(in); p.space_middle = optional_int(in);
    p.space_bottom = optional_int(in); p.kerning = in.integer(); p.ruby_kerning = in.integer();
    std::string_view align;
    if (in.boolean()) {
        align = text(in,8);
        if (align != "left" && align != "center" && align != "right" && align != "equalize")
            invalid("unsupported portable font alignment");
        if (owning) p.align = std::string(align);
    }
    if (version >= 2) {
        s.alpha = finite_scalar(in); s.rotate = finite_scalar(in); s.xscale = finite_scalar(in); s.yscale = finite_scalar(in);
        s.vertical = in.boolean();
    }
    validate_portable_font_style(s,version);
    bytes = 128 + face.size() + ruby.size() + align.size() + (version >= 2 ? 17 : 0);
    if (retained_bytes) *retained_bytes = 128 + face.size() + ruby.size() + (version >= 2 ? 17 : 0);
    if (align_view) *align_view = align.empty() ? std::string_view("left") : align;
    if (owning) { s.face = face; s.ruby_face = ruby; }
    return s;
}
template<class W> void page(W& out, const PortableContinuousTextPage& p, std::uint32_t version) {
    out.number(p.generation,8); out.number(p.lines.size(),4);
    for (const auto& line : p.lines) {
        out.real(line.width); out.real(line.height); out.number(line.cells.size(),4);
        for (const auto& cell : line.cells) { out.number(cell.id,4); out.real(cell.x); out.real(cell.height); }
    }
    out.number(bool(p.observed),1); if (!p.observed) return;
    const auto& o = *p.observed;
    out.scalar(o.completed_height); out.number(static_cast<std::uint32_t>(o.indent_range),4);
    for (bool v : {o.indent_nest,o.logical_range,o.skip_prohibit_once,o.moving_head,o.ready}) out.number(v,1);
    out.number(o.indent_widths.size(),4); for (float v : o.indent_widths) out.scalar(v);
    out.number(o.indent_closers.size(),4); for (auto v : o.indent_closers) out.number(v,4);
    out.number(o.indent_pairs.size(),4); for (const auto& v : o.indent_pairs) { out.number(v.first,4); out.number(v.second,4); }
    for (const auto* set : {&o.wordparts,&o.head,&o.foot}) {
        out.number(set->size(),4); for (auto v : *set) out.number(v,4);
    }
    out.number(o.lines.size(),4);
    for (const auto& line : o.lines) {
        out.scalar(line.width); out.scalar(line.height); out.number(line.characters,4); out.number(line.automatic,1);
        if (version >= 2) {
            out.number(line.ready_origin_known,1); out.scalar(line.ready_x); out.scalar(line.ready_y);
        }
        if (version >= 3) { out.number(line.vertical,1); out.scalar(line.ready_anchor_x); out.scalar(line.ready_anchor_y); }
        out.number(line.blocks.size(),4);
        for (const auto& block : line.blocks) {
            for (float v : {block.width,block.height,block.main_y,block.x,block.y}) out.scalar(v);
            out.number(block.flags,4); out.number(block.cells.size(),4);
            for (const auto& cell : block.cells) { out.number(cell.id,4); out.scalar(cell.advance); out.scalar(cell.local_x); }
            if (version >= 3) {
                out.scalar(block.ruby_y); out.number(block.ruby_cells.size(),4);
                for (const auto& cell : block.ruby_cells) { out.number(cell.id,4); out.scalar(cell.advance); out.scalar(cell.local_x); }
            }
        }
    }
}
template<class W> void character(W& out, const TextCharacterState& c) {
    for (double v : {c.left,c.top,c.scale_x,c.scale_y,c.rotate}) out.real(v);
}
TextCharacterState character(ValueReader& in) {
    return {metric(in),metric(in),metric(in),metric(in),metric(in)};
}
template<class W> void assignment_configuration(W& out, const TextAlphaTween& spec) {
    out.real(spec.delta); out.number(spec.duration,4); out.number(spec.glyph_delay,4);
    out.number(static_cast<unsigned>(spec.direction),1); out.number(spec.observed_float_alpha,1);
    out.number(static_cast<unsigned>(spec.property),1); out.number(static_cast<unsigned>(spec.ease),4);
    out.number(static_cast<std::uint32_t>(spec.yoyo),4); out.number(spec.entire_block,1); out.number(spec.random_delay,1);
}
template<class W> void assignment_tables(W& out, const std::vector<TextTweenDelayTables>& tables) {
    out.number(tables.size(),4);
    for (const auto& table : tables) {
        out.number(table.id,8); out.number(table.configuration_index,4); out.number(table.cursor,4);
        assignment_configuration(out,table.configuration);
        const auto integers = [&](const auto& values, unsigned width) {
            out.number(values.size(),4); for (const auto value : values) out.number(value,width);
        };
        integers(table.main_targets,4); integers(table.main_ranks,4); integers(table.ruby_targets,4);
        out.number(table.ruby_ranks.size(),4); for (const auto value : table.ruby_ranks) out.scalar(value);
        integers(table.block_targets,4); integers(table.block_ranks,4); integers(table.selected_blocks,4);
        integers(table.registrations,8);
    }
}
template<class W> void write_text_page(W& out, const std::vector<PortableTextBlock>& blocks,
        const std::vector<PortableTextTween>& tweens, std::uint32_t version,
        const std::vector<PortableTextActualBlock>& receivers, bool receivers_dirty,
        const std::vector<TextTweenDelayTables>& tables) {
    out.number(blocks.size(),4);
    for (const auto& b : blocks) {
        out.number(b.first_id,4); out.number(bool(b.missing_font),1);
        if (b.missing_font) { out.real(b.missing_font->width); out.real(b.missing_font->height); }
        out.number(b.glyphs.size(),4);
        for (const auto& g : b.glyphs) {
            out.number(g.id,4); out.number(g.image,8);
            out.real(g.bearing_x); out.real(g.bearing_y); out.real(g.advance); rect(out,g.source);
            out.real(g.pen.x); out.real(g.pen.y);
            for (double c : {g.tint.r,g.tint.g,g.tint.b,g.tint.a}) out.real(c);
            out.number(static_cast<unsigned>(g.sampling),1); out.real(g.birth_opacity); out.real(g.opacity);
            out.number(g.advance_only,1); out.number(g.missing_font,1); out.number(g.observed_alpha,1);
            if (version >= 3) {
                character(out,g.birth_character); character(out,g.character);
                for (double v : {g.layout.a,g.layout.b,g.layout.c,g.layout.d,g.layout.tx,g.layout.ty}) out.real(v);
                out.number(bool(g.tween_ordinal),1); if (g.tween_ordinal) out.scalar(*g.tween_ordinal);
                out.number(g.ruby_annotation,1); out.number(bool(g.emphasis_glyph),1);
                if (g.emphasis_glyph) {
                    const auto& e = *g.emphasis_glyph; out.number(e.image,8);
                    out.real(e.bearing_x); out.real(e.bearing_y); out.real(e.advance); rect(out,e.source);
                }
                for (double c : {g.emphasis_tint.r,g.emphasis_tint.g,g.emphasis_tint.b,g.emphasis_tint.a}) out.real(c);
                out.number(bool(g.emphasis_solid),1);
                if (g.emphasis_solid) {
                    const auto& r = *g.emphasis_solid; for (double v : {r.x,r.y,r.width,r.height}) out.real(v);
                }
                out.number(g.emphasized,1); out.real(g.square_alpha); out.number(bool(g.square_pulse),1);
                if (g.square_pulse) {
                    const auto& p = *g.square_pulse; out.real(p.from); out.real(p.to); optional_number(out,p.start);
                    out.number(static_cast<std::uint32_t>(p.yoyo),4); out.number(p.reverse,1);
                }
            }
        }
    }
    if (version >= 4) {
        out.number(receivers_dirty,1);
        out.number(receivers.size(),4);
        for (const auto& receiver : receivers) {
            const auto& layout = receiver.layout;
            out.number(layout.id,4); out.number(layout.characters.size(),4);
            for (const auto id : layout.characters) out.number(id,4);
            for (double value : {layout.origin.x,layout.origin.y,layout.absolute_origin.x,layout.absolute_origin.y,
                                 layout.width,layout.height}) out.real(value);
            out.real(receiver.opacity); character(out,receiver.character);
        }
    }
    out.number(tweens.size(),4);
    for (const auto& t : tweens) {
        out.number(t.glyph,4); out.real(t.from); out.real(t.to); out.number(t.duration,4); out.number(t.delay,4);
        optional_number(out,t.start); out.number(t.observed_alpha,1);
        if (version >= 3) { out.number(static_cast<unsigned>(t.property),1); out.number(t.finished,1); }
        if (version >= 4) {
            out.number(static_cast<unsigned>(t.target_kind),1); out.number(static_cast<unsigned>(t.ease),4);
            out.number(static_cast<std::uint32_t>(t.yoyo),4); out.number(t.reverse,1);
            out.number(t.registration,8); out.scalar(t.delay_rank); out.number(t.reserved,1);
        }
        if (version >= 5) out.number(t.ordinary_query_owned,1);
    }
    if (version >= 4) assignment_tables(out,tables);
}
template<class W> void body(W& out, const PortableTextState& s) {
    out.text(s.text.selected); optional_number(out,s.text.clock);
    if (s.version >= 4) {
        out.number(s.text.next_tween,8); out.number(s.text.delay_random_state,8); out.number(s.text.next_delay_table,8);
    }
    out.number(s.text.messages.size(),4);
    for (const auto& m : s.text.messages) {
        out.number(m.owner,8); out.number(bool(m.name),1); if (m.name) out.text(*m.name);
        out.number(m.prepared,1); out.number(m.cursor,4); out.number(m.next_glyph_id,4); optional_rect(out,m.clip);
        write_text_page(out,m.blocks,m.tweens,s.version,m.actual_blocks,m.actual_blocks_dirty,m.delay_tables);
        if (s.version >= 3) {
            out.number(m.generation,8); out.number(bool(m.outgoing),1);
            if (m.outgoing) {
                const auto& p = *m.outgoing;
                out.number(p.prepared,1); out.number(p.generation,8); optional_rect(out,p.clip);
                write_text_page(out,p.blocks,p.tweens,s.version,p.actual_blocks,p.actual_blocks_dirty,p.delay_tables);
            }
        }
    }
    out.real(s.geometry.width); out.real(s.geometry.height); out.real(s.geometry.line_spacing);
    out.real(s.geometry.origin.x); out.real(s.geometry.origin.y); out.number(static_cast<unsigned>(s.layout_mode),1);
    out.number(s.stack.size(),4); for (const auto& name : s.stack) out.text(name);
    style(out,s.fonts.defaults,s.fonts.version); out.number(s.fonts.messages.size(),4);
    for (const auto& entry : s.fonts.messages) {
        out.text(entry.first);
        for (const auto* stack : {&entry.second.active,&entry.second.page_start}) {
            out.number(stack->size(),4); for (const auto& font : *stack) style(out,font,s.fonts.version);
        }
    }
    out.number(s.font_archive.faces.empty() && s.backends.empty() ? 1 : 2,4);
    out.text(s.font_archive.backend_identity); out.number(s.font_archive.face_index,4);
    out.number(s.font_archive.faces.size(),4);
    for (const auto& face : s.font_archive.faces) {
        out.number(face.id,4); out.text(face.source); out.number(face.encoded_bytes,8);
        for (const auto c : face.encoded_sha1) out.number(static_cast<unsigned char>(c),1);
    }
    out.number(s.backends.size(),4);
    for (const auto& entry : s.backends) {
        const auto& b = entry.second; out.text(entry.first); out.text(b.requested_face); out.text(b.active_face);
        out.number(b.requested_size,4); out.number(b.active_font,4); out.number(b.resource_missing,1);
        out.number(b.requested_flags,1); out.number(b.active_size,4); out.number(b.active_flags,1);
    }
    out.number(s.pages.size(),4); for (const auto& entry : s.pages) { out.text(entry.first); page(out,entry.second,s.version); }
    out.number(s.layered.size(),4); for (const auto& entry : s.layered) { out.text(entry.first); out.number(entry.second,1); }
    out.number(s.tween_configuration.size(),4);
    for (const auto& entry : s.tween_configuration) {
        out.text(entry.first);
        for (const auto& table : entry.second) {
            out.number(table.size(),4);
            for (const auto& t : table) {
                out.real(t.delta); out.number(t.duration,4); out.number(t.glyph_delay,4);
                out.number(static_cast<unsigned>(t.direction),1); out.number(t.observed_float_alpha,1);
                if (s.version >= 3) out.number(static_cast<unsigned>(t.property),1);
                if (s.version >= 4) {
                    out.number(static_cast<unsigned>(t.ease),4); out.number(static_cast<std::uint32_t>(t.yoyo),4);
                    out.number(t.entire_block,1); out.number(t.random_delay,1);
                }
            }
        }
    }
    out.number(s.retained_layouts.size(),4);
    for (const auto& entry : s.retained_layouts) { out.number(entry.first,8); style(out,entry.second.font,s.fonts.version); page(out,entry.second.page,s.version); }
    if (s.version >= 3) {
        out.number(s.outgoing_layouts.size(),4);
        for (const auto& entry : s.outgoing_layouts) {
            out.number(entry.first,8); style(out,entry.second.font,s.fonts.version); page(out,entry.second.page,s.version);
        }
    }
    if (s.version >= 6) {
        out.number(s.next_link,8); out.number(s.links.size(),4);
        for (const auto& entry : s.links) {
            out.number(entry.first,8); out.number(entry.second.size(),4);
            for (const auto& link : entry.second) {
                out.number(link.id,8); closed_link_tag(out,link.event);
                out.number(link.enabled,1); out.number(link.hovered,1); out.number(link.square,1);
                for (const auto color : link.colors) out.number(color,4);
                out.number(link.characters.size(),4);
                for (const auto character : link.characters) out.number(character,4);
            }
        }
    }
}
struct ReadyStyle {
    unsigned size = 24, shadow = 0, outline = 0, ruby_shadow = 0, ruby_outline = 0, ruby_size = 0;
    int space_top = 0, space_middle = 0, space_bottom = 0;
    std::optional<int> left, top, width, height;
    std::string_view align = "left";
    ReadyStyle() = default;
    ReadyStyle(const FontStyle& s, std::string_view a)
        : size(s.size), shadow(s.shadow), outline(s.outline), ruby_shadow(s.ruby_shadow), ruby_outline(s.ruby_outline),
          ruby_size(s.layout.ruby_size.value_or(0)), space_top(s.layout.space_top.value_or(0)),
          space_middle(s.layout.space_middle.value_or(0)), space_bottom(s.layout.space_bottom.value_or(0)),
          left(s.layout.left), top(s.layout.top), width(s.layout.width), height(s.layout.height), align(a) {}
};
struct MessageView {
    std::string_view name; bool named = false; std::uint32_t glyphs = 0;
    ReadyStyle active;
    std::uint64_t generation = 0, outgoing_generation = 0;
    std::uint32_t outgoing_glyphs = 0;
    bool outgoing = false;
    bool receivers_dirty = false, outgoing_receivers_dirty = false;
    bool receivers_present = false, outgoing_receivers_present = false;
};
struct Scan {
    const PortableImages& catalog;
    PortableTextWireLimits limits;
    Charge total{288 * 1024 * 1024}, owned, fonts{FontState::maximum_bytes};
    std::array<MessageView,FontState::maximum_messages> messages{};
    std::size_t message_count = 0, named_count = 0, blocks = 0, glyphs = 0, tweens = 0;
    std::size_t receivers = 0, registration_count = 0;
    std::uint64_t next_tween = 1;
    std::uint64_t next_delay_table = 1;
    std::array<std::uint64_t,2048> registrations{};
    std::array<std::uint64_t,2048> delay_table_ids{};
    std::size_t delay_table_count = 0;
    std::array<PortableImageId,2048> atlases{};
    std::size_t atlas_count = 0, atlas_bytes = 0;
    std::optional<std::uint64_t> clock;
    bool continuous = false;
    std::uint32_t version;
    Scan(const PortableImages& images, PortableTextWireLimits value, std::uint32_t archive_version)
        : catalog(images), limits(value), owned{value.state.owned.max_payload_bytes}, version(archive_version) {}
    std::size_t named(std::string_view name) const {
        for (std::size_t i = 0; i < message_count; ++i)
            if (messages[i].named && messages[i].name == name) return i;
        invalid("portable text wire references a missing named owner"); return 0;
    }
    const PortableImage& image(PortableImageId id) {
        for (const auto& value : catalog.images) if (value.id == id) return value;
        invalid("portable text wire image ID is absent from the shared catalog"); return catalog.images.front();
    }
    void atlas(PortableImageId id) {
        for (std::size_t i = 0; i < atlas_count; ++i) if (atlases[i] == id) return;
        bound(atlas_count + 1,limits.state.owned.max_atlases);
        const auto& entry = image(id);
        const auto bytes = std::size_t(entry.width) * entry.height * 4;
        if (bytes > limits.state.owned.max_image_bytes - atlas_bytes)
            throw std::length_error("portable text referenced image budget exceeded");
        atlas_bytes += bytes; atlases[atlas_count++] = id; owned.add(bytes);
    }
};
std::optional<std::uint64_t> optional64(ValueReader& in) { if (!in.boolean()) return {}; return in.number(8); }
void check_opacity(double value, bool observed) {
    if (!std::isfinite(value) || (observed ? !std::isfinite(static_cast<float>(value)) : value < 0 || value > 1))
        invalid("invalid portable text wire opacity");
}
double block_metric(ValueReader& in, bool nonnegative = false) {
    const auto value = metric(in,false,nonnegative);
    if (value != double(static_cast<float>(value)))
        invalid("portable actual Block metric is not widened binary32");
    return value;
}
std::bitset<1024> read_actual_blocks(ValueReader& in, std::vector<PortableTextActualBlock>* out,
        std::uint32_t glyphs, bool dirty, Scan& scan) {
    const auto count = in.number(4);
    bound(count,scan.limits.state.owned.max_blocks - scan.receivers);
    scan.receivers += static_cast<std::size_t>(count);
    std::bitset<1024> ids;
    std::bitset<2048> members;
    if (out) out->reserve(static_cast<std::size_t>(count));
    for (std::uint64_t i = 0; i < count; ++i) {
        PortableTextActualBlock receiver;
        auto& layout = receiver.layout;
        layout.id = static_cast<std::uint32_t>(in.number(4));
        if (layout.id >= 1024 || ids.test(layout.id)) invalid("portable actual Block identities are invalid");
        ids.set(layout.id);
        const auto member_count = in.number(4); bound(member_count,2048);
        if (out) layout.characters.reserve(static_cast<std::size_t>(member_count));
        for (std::uint64_t j = 0; j < member_count; ++j) {
            const auto id = static_cast<std::uint32_t>(in.number(4));
            if (id >= glyphs || members.test(id)) invalid("portable actual Block has absent/duplicate members");
            members.set(id); if (out) layout.characters.push_back(id);
        }
        layout.origin = {block_metric(in),block_metric(in)};
        layout.absolute_origin = {block_metric(in),block_metric(in)};
        layout.width = block_metric(in,true); layout.height = block_metric(in,true);
        receiver.opacity = opacity(in,true);
        if (receiver.opacity != double(static_cast<float>(receiver.opacity)))
            invalid("portable actual Block opacity is not widened binary32");
        receiver.character = {block_metric(in),block_metric(in),block_metric(in),block_metric(in),block_metric(in)};
        scan.owned.add(104 + 4 * static_cast<std::size_t>(member_count));
        if (out) out->push_back(std::move(receiver));
    }
    if (!dirty && count && members.count() != glyphs) invalid("portable actual Block catalogue omits current characters");
    return ids;
}
struct BorrowedNumbers {
    std::string_view bytes;
    std::size_t count = 0;
    unsigned width = 4;
    std::uint64_t number(std::size_t index) const {
        ValueReader value(bytes.substr(index * width,width)); return value.number(width);
    }
    float scalar(std::size_t index) const {
        ValueReader value(bytes.substr(index * width,width)); return value.scalar();
    }
    std::size_t find(std::uint64_t value) const {
        for (std::size_t i = 0; i < count; ++i) if (number(i) == value) return i;
        return count;
    }
};
BorrowedNumbers numbers(ValueReader& in, std::size_t maximum, unsigned width = 4) {
    const auto count = in.number(4); bound(count,maximum);
    return {in.take(count * width),static_cast<std::size_t>(count),width};
}
TextAlphaTween assignment_configuration(ValueReader& in) {
    TextAlphaTween spec; spec.delta = metric(in); spec.duration = static_cast<std::uint32_t>(in.number(4));
    spec.glyph_delay = static_cast<std::uint32_t>(in.number(4)); spec.direction = static_cast<TextAlphaDirection>(in.number(1));
    spec.observed_float_alpha = in.boolean(); spec.property = static_cast<TextTweenProperty>(in.number(1));
    spec.ease = static_cast<TextTweenEase>(in.number(4)); spec.yoyo = in.integer();
    spec.entire_block = in.boolean(); spec.random_delay = in.boolean();
    if (spec.property > TextTweenProperty::rotate || spec.direction > TextAlphaDirection::to_offset
        || static_cast<unsigned>(spec.ease) > 31 || spec.yoyo < -1 || spec.duration > INT32_MAX
        || (!spec.duration && !spec.observed_float_alpha)
        || (!spec.observed_float_alpha && (spec.property != TextTweenProperty::alpha
            || spec.ease != TextTweenEase::none || spec.yoyo || spec.entire_block || spec.random_delay))
        || (spec.observed_float_alpha && spec.glyph_delay > INT32_MAX))
        invalid("portable actual assignment configuration is invalid");
    return spec;
}
void read_assignment_tables(ValueReader& in, std::vector<TextTweenDelayTables>* out,
        const std::array<PortableTextTween,2048>& work, std::size_t work_count,
        const std::array<std::uint8_t,2048>& flags, std::uint32_t glyphs,
        const std::bitset<1024>& block_targets, Scan& scan) {
    const auto count = in.number(4); bound(count,work_count);
    if (out) out->reserve(static_cast<std::size_t>(count));
    std::bitset<2048> linked;
    std::uint64_t previous_table = 0;
    for (std::uint64_t i = 0; i < count; ++i) {
        TextTweenDelayTables table;
        table.id = in.number(8); table.configuration_index = static_cast<std::uint32_t>(in.number(4));
        table.cursor = static_cast<std::uint32_t>(in.number(4));
        const auto ids_end = scan.delay_table_ids.begin() + scan.delay_table_count;
        if (!table.id || table.id <= previous_table || table.id >= scan.next_delay_table || table.configuration_index >= 8 || table.cursor > glyphs
            || std::find(scan.delay_table_ids.begin(),ids_end,table.id) != ids_end)
            invalid("portable assignment table identity/cursor is invalid");
        previous_table = table.id;
        bound(scan.delay_table_count + 1,scan.delay_table_ids.size());
        scan.delay_table_ids[scan.delay_table_count++] = table.id;
        table.configuration = assignment_configuration(in);
        const auto main = numbers(in,2048), main_ranks = numbers(in,2048);
        const auto ruby = numbers(in,2048), ruby_ranks = numbers(in,2048);
        const auto blocks = numbers(in,1024), block_ranks = numbers(in,1024), selected = numbers(in,1024);
        const auto registrations = numbers(in,work_count,8);
        if (main.count != main_ranks.count || ruby.count != ruby_ranks.count || blocks.count != block_ranks.count
            || !registrations.count) invalid("portable assignment table cardinalities are invalid");
        std::bitset<2048> table_characters;
        std::bitset<1024> table_blocks, selected_blocks;
        for (std::size_t j = 0; j < main.count; ++j) {
            const auto id = main.number(j);
            if (id >= glyphs || (flags[id] & 8) || table_characters.test(id) || main_ranks.number(j) > 2048)
                invalid("portable main delay table target/rank is invalid");
            table_characters.set(id);
        }
        for (std::size_t j = 0; j < ruby.count; ++j) {
            const auto id = ruby.number(j); const auto rank = ruby_ranks.scalar(j);
            if (id >= glyphs || !(flags[id] & 8) || table_characters.test(id)
                || !std::isfinite(rank) || rank < 0 || rank > 2048)
                invalid("portable Ruby delay table target/rank is invalid");
            table_characters.set(id);
        }
        for (std::size_t j = 0; j < blocks.count; ++j) {
            const auto id = blocks.number(j);
            if (id >= block_targets.size() || !block_targets.test(id) || table_blocks.test(id) || block_ranks.number(j) > 2048)
                invalid("portable Block delay table target/rank is invalid");
            table_blocks.set(id);
        }
        for (std::size_t j = 0; j < selected.count; ++j) {
            const auto id = selected.number(j);
            if (id >= table_blocks.size() || !table_blocks.test(id) || selected_blocks.test(id))
                invalid("portable selected Block table target is invalid");
            selected_blocks.set(id);
        }
        std::size_t previous = 0; bool first = true;
        for (std::size_t j = 0; j < registrations.count; ++j) {
            const auto registration = registrations.number(j);
            std::size_t index = 0;
            while (index < work_count && work[index].registration != registration) ++index;
            if (index == work_count || linked.test(index) || (!first && index <= previous))
                invalid("portable assignment registration owner/order is invalid");
            linked.set(index); previous = index; first = false;
            const auto& tween = work[index]; const auto& spec = table.configuration;
            if (tween.property != spec.property || tween.duration != spec.duration
                || tween.observed_alpha != spec.observed_float_alpha || tween.ease != spec.ease
                || (tween.target_kind == TextTweenTargetKind::block) != spec.entire_block
                || (spec.yoyo == -1 ? tween.yoyo != -1 : tween.yoyo < 0 || tween.yoyo > spec.yoyo
                    || tween.reverse != bool((spec.yoyo - tween.yoyo) & 1)))
                invalid("portable assignment configuration differs from its registered work");
            float rank = 0; bool annotation = false;
            if (spec.entire_block) {
                const auto ordinal = selected.find(tween.glyph);
                if (ordinal == selected.count || ordinal >= block_ranks.count) invalid("portable Block work is absent from its table");
                rank = float(block_ranks.number(ordinal));
            } else {
                const auto ordinal = main.find(tween.glyph);
                if (ordinal != main.count) rank = float(main_ranks.number(ordinal));
                else {
                    const auto ruby_ordinal = ruby.find(tween.glyph);
                    if (ruby_ordinal == ruby.count) invalid("portable glyph work is absent from its table");
                    annotation = true; rank = ruby_ranks.scalar(ruby_ordinal);
                }
            }
            const auto resolved = spec.observed_float_alpha && annotation
                ? double(float(rank * float(spec.glyph_delay))) : double(rank) * spec.glyph_delay;
            if (rank != tween.delay_rank || !std::isfinite(resolved) || resolved < 0 || resolved > UINT32_MAX
                || std::uint32_t(resolved) != tween.delay)
                invalid("portable resolved delay differs from its selected table");
        }
        scan.owned.add(96 + 8 * main.count + 8 * ruby.count + 8 * blocks.count + 4 * selected.count + 8 * registrations.count);
        if (out) {
            const auto copy_numbers = [](const BorrowedNumbers& values, auto& destination) {
                destination.reserve(values.count);
                for (std::size_t j = 0; j < values.count; ++j)
                    destination.push_back(static_cast<typename std::decay_t<decltype(destination)>::value_type>(values.number(j)));
            };
            copy_numbers(main,table.main_targets); copy_numbers(main_ranks,table.main_ranks);
            copy_numbers(ruby,table.ruby_targets);
            table.ruby_ranks.reserve(ruby_ranks.count);
            for (std::size_t j = 0; j < ruby_ranks.count; ++j) table.ruby_ranks.push_back(ruby_ranks.scalar(j));
            copy_numbers(blocks,table.block_targets); copy_numbers(block_ranks,table.block_ranks);
            copy_numbers(selected,table.selected_blocks); copy_numbers(registrations,table.registrations);
            out->push_back(std::move(table));
        }
    }
    if (linked.count() != work_count) invalid("portable registered work lacks its owning assignment table");
}
std::uint32_t read_text_page(ValueReader& in, std::vector<PortableTextBlock>* blocks,
    std::vector<PortableTextTween>* tweens, std::optional<std::uint32_t> expected, bool retained, Scan& scan,
    std::vector<PortableTextActualBlock>* receivers, bool& receivers_dirty, bool& receivers_present,
    std::vector<TextTweenDelayTables>* tables, bool outgoing) {
    const auto block_count = in.number(4); bound(block_count,scan.limits.state.owned.max_blocks - scan.blocks);
    scan.blocks += static_cast<std::size_t>(block_count);
    std::uint32_t next = 0; std::array<std::uint8_t,2048> flags{};
    if (blocks) blocks->reserve(static_cast<std::size_t>(block_count));
    for (std::uint64_t b = 0; b < block_count; ++b) {
        PortableTextBlock block; block.first_id = static_cast<std::uint32_t>(in.number(4));
        if (block.first_id != next) invalid("portable text wire block boundary is invalid");
        if (in.boolean()) {
            const auto width = in.real(), height = metric(in,true);
            if (width != 0) invalid("portable missing-font block width must be zero");
            block.missing_font = MissingFontBlockMetrics{width,height};
        }
        const auto glyph_count = in.number(4);
        bound(glyph_count,scan.limits.state.owned.max_glyphs - scan.glyphs);
        if (!glyph_count && !block.missing_font) invalid("portable text wire empty block lacks its producer");
        scan.glyphs += static_cast<std::size_t>(glyph_count); scan.owned.add(32);
        if (blocks) block.glyphs.reserve(static_cast<std::size_t>(glyph_count));
        for (std::uint64_t g = 0; g < glyph_count; ++g) {
            PortableTextGlyph glyph; glyph.id = static_cast<std::uint32_t>(in.number(4)); glyph.image = in.number(8);
            if (glyph.id != next || next >= 2048 || (expected && next >= *expected)) invalid("portable text wire logical glyph IDs are not dense");
            glyph.bearing_x = metric(in); glyph.bearing_y = metric(in); glyph.advance = metric(in); glyph.source = rect(in);
            glyph.pen = {metric(in),metric(in)};
            glyph.tint = {in.real(),in.real(),in.real(),in.real()}; validate_color(glyph.tint);
            glyph.sampling = static_cast<Sampling>(in.number(1)); validate_sampling(glyph.sampling);
            glyph.birth_opacity = opacity(in,false); glyph.opacity = in.real();
            glyph.advance_only = in.boolean(); glyph.missing_font = in.boolean(); glyph.observed_alpha = in.boolean();
            check_opacity(glyph.opacity,glyph.observed_alpha);
            if (scan.version >= 3) {
                glyph.birth_character = character(in); glyph.character = character(in);
                glyph.layout = {in.real(),in.real(),in.real(),in.real(),in.real(),in.real()}; validate_affine(glyph.layout);
                if (in.boolean()) {
                    const auto ordinal = in.scalar();
                    if (!std::isfinite(ordinal) || ordinal < 0 || ordinal > 2048) invalid("invalid actual text delay ordinal");
                    glyph.tween_ordinal = ordinal;
                }
                glyph.ruby_annotation = in.boolean();
                if (in.boolean()) {
                    PortableTextFontGlyph e; e.image = in.number(8);
                    e.bearing_x = metric(in); e.bearing_y = metric(in); e.advance = metric(in); e.source = rect(in);
                    if (!e.image || glyph.advance_only || glyph.missing_font || e.bearing_x != glyph.bearing_x
                        || e.bearing_y != glyph.bearing_y || e.advance != glyph.advance
                        || e.source.width != glyph.source.width || e.source.height != glyph.source.height)
                    invalid("portable emphasis differs from its owning glyph geometry");
                    const auto& image = scan.image(e.image); const auto& r = e.source;
                    if (r.x < 0 || r.y < 0 || r.width <= 0 || r.height <= 0
                        || std::uint64_t(r.x) + unsigned(r.width) > image.width
                        || std::uint64_t(r.y) + unsigned(r.height) > image.height)
                    invalid("portable emphasis crop exceeds its catalog atlas");
                    scan.atlas(e.image); glyph.emphasis_glyph = e;
                }
                glyph.emphasis_tint = {in.real(),in.real(),in.real(),in.real()}; validate_color(glyph.emphasis_tint);
                if (in.boolean()) {
                    FloatRect r{metric(in),metric(in),metric(in,true),metric(in,true)};
                    if (glyph.missing_font || glyph.emphasis_glyph) invalid("portable square has an incompatible glyph role");
                    glyph.emphasis_solid = r;
                }
                glyph.emphasized = in.boolean(); glyph.square_alpha = opacity(in,false);
                if (in.boolean()) {
                    PortableTextSquarePulse p; p.from = opacity(in,false); p.to = opacity(in,false); p.start = optional64(in);
                    p.yoyo = in.integer(); p.reverse = in.boolean();
                    if (!glyph.emphasis_solid || p.yoyo < -1 || (p.start && (!scan.clock || !*p.start
                        || *p.start > *scan.clock || *p.start > UINT32_MAX - 500))) invalid("invalid portable square pulse owner/clock");
                    glyph.square_pulse = p;
                }
                scan.owned.add(174 + (glyph.tween_ordinal ? 4 : 0) + (glyph.emphasis_glyph ? 48 : 0)
                    + (glyph.emphasis_solid ? 32 : 0) + (glyph.square_pulse ? 22 + (glyph.square_pulse->start ? 8 : 0) : 0));
            }
            if (block.missing_font && !glyph.missing_font) invalid("portable missing block has an ordinary glyph");
            if (glyph.missing_font) {
                if (glyph.image || glyph.advance_only || glyph.advance || glyph.bearing_x || glyph.bearing_y
                    || glyph.source.x || glyph.source.y || glyph.source.width || glyph.source.height)
                invalid("portable missing-font glyph lost its exact metrics");
            } else if (glyph.advance_only) {
                if (glyph.image || glyph.advance <= 0) invalid("portable text whitespace lacks real advance");
            } else {
                if (!glyph.image) invalid("portable text drawable lacks an image");
                const auto& image = scan.image(glyph.image); const auto& r = glyph.source;
                if (r.x < 0 || r.y < 0 || r.width <= 0 || r.height <= 0
                    || std::uint64_t(r.x) + unsigned(r.width) > image.width
                    || std::uint64_t(r.y) + unsigned(r.height) > image.height)
                invalid("portable text wire glyph crop exceeds its catalog image");
                Affine2D transform; transform.tx = glyph.pen.x + glyph.bearing_x; transform.ty = glyph.pen.y + glyph.bearing_y;
                validate_affine(transform);
            }
            if (glyph.image) scan.atlas(glyph.image);
            flags[next++] = std::uint8_t(glyph.advance_only) | std::uint8_t(glyph.missing_font << 1)
            | std::uint8_t(glyph.observed_alpha << 2) | std::uint8_t(glyph.ruby_annotation << 3);
            scan.owned.add(128); if (blocks) block.glyphs.push_back(std::move(glyph));
        }
        if (blocks) blocks->push_back(std::move(block));
    }
    if (expected && next != *expected) invalid("portable text wire glyph count differs from its owner end");
    std::bitset<1024> block_targets;
    if (scan.version >= 4) {
        receivers_dirty = in.boolean(); scan.owned.add(1);
        block_targets = read_actual_blocks(in,receivers,next,receivers_dirty,scan);
        receivers_present = block_targets.any();
    }
    const auto tween_count = in.number(4); bound(tween_count,scan.limits.state.owned.max_tweens - scan.tweens);
    if (scan.version < 3 && retained && tween_count) invalid("portable retained text active handles are unsupported");
    scan.tweens += static_cast<std::size_t>(tween_count); std::array<std::bitset<2048>,6> targets;
    if (tweens) tweens->reserve(static_cast<std::size_t>(tween_count));
    std::array<PortableTextTween,2048> page_work;
    for (std::uint64_t t = 0; t < tween_count; ++t) {
        PortableTextTween tween; tween.glyph = static_cast<std::uint32_t>(in.number(4));
        tween.from = in.real(); tween.to = in.real(); tween.duration = static_cast<std::uint32_t>(in.number(4));
        tween.delay = static_cast<std::uint32_t>(in.number(4)); tween.start = optional64(in); tween.observed_alpha = in.boolean();
        if (scan.version >= 3) { tween.property = static_cast<TextTweenProperty>(in.number(1)); tween.finished = in.boolean(); }
        if (scan.version >= 4) {
            tween.target_kind = static_cast<TextTweenTargetKind>(in.number(1));
            tween.ease = static_cast<TextTweenEase>(in.number(4)); tween.yoyo = in.integer();
            tween.reverse = in.boolean(); tween.registration = in.number(8);
            tween.delay_rank = finite_scalar(in); tween.reserved = in.boolean();
            if (tween.target_kind > TextTweenTargetKind::block || static_cast<unsigned>(tween.ease) > 31
                || tween.yoyo < -1 || !tween.registration || tween.registration >= scan.next_tween
                || tween.delay_rank < 0 || tween.delay_rank > 2048 || tween.reserved != !bool(tween.start))
                invalid("portable text wire registration/easing/phase is invalid");
            const auto end = scan.registrations.begin() + scan.registration_count;
            if (std::find(scan.registrations.begin(),end,tween.registration) != end)
                invalid("portable text wire registration is shared by different activities");
            bound(scan.registration_count + 1,scan.registrations.size());
            scan.registrations[scan.registration_count++] = tween.registration;
        }
        // The default remains true for every old version, regardless of finished.
        if (scan.version >= 5) tween.ordinary_query_owned = in.boolean();
        if (!tween.ordinary_query_owned && (outgoing || !tween.observed_alpha || !tween.finished))
            invalid("portable text wire released query requires finished observed normal work");
        if (tween.property > TextTweenProperty::rotate || (tween.property != TextTweenProperty::alpha && !tween.observed_alpha))
            invalid("invalid portable text wire property/interpolation kind");
        const auto property = static_cast<unsigned>(tween.property);
        if (tween.property == TextTweenProperty::alpha) { check_opacity(tween.from,tween.observed_alpha); check_opacity(tween.to,tween.observed_alpha); }
        else if (!std::isfinite(tween.from) || !std::isfinite(tween.to) || std::abs(tween.from) > 1000000 || std::abs(tween.to) > 1000000)
            invalid("portable character tween endpoints exceed finite bounds");
        const bool block_target = tween.target_kind == TextTweenTargetKind::block;
        if (block_target && (tween.glyph >= block_targets.size() || !block_targets.test(tween.glyph) || !tween.observed_alpha))
            invalid("portable text wire tween references an absent actual Block");
        if ((!block_target && (tween.glyph >= next || (flags[tween.glyph] & 2)
                || (tween.observed_alpha && (flags[tween.glyph] & 1))
                || (tween.property == TextTweenProperty::alpha && bool(flags[tween.glyph] & 4) != tween.observed_alpha)))
            || (scan.version < 4 && (targets[property].test(tween.glyph) || tween.duration > INT32_MAX))
            || (!tween.duration && !tween.observed_alpha)
            || (scan.version < 4 && tween.observed_alpha && tween.delay > INT32_MAX))
        invalid("invalid portable text wire tween target/type/duration");
        if (scan.version < 4) targets[property].set(tween.glyph);
        if (tween.start) {
            if (!scan.clock || tween.duration > UINT64_MAX - *tween.start
                || (tween.observed_alpha && (!*tween.start || *tween.start + tween.duration > UINT32_MAX)))
            invalid("portable text wire tween anchor is invalid");
            if (!tween.finished && (scan.version < 4 || !tween.yoyo) && *scan.clock >= *tween.start + tween.duration
                && (!tween.observed_alpha || *scan.clock > *tween.start))
                invalid("portable text wire retains a retired tween");
        }
        scan.owned.add(48 + (scan.version >= 3 ? 2 : 0) + (scan.version >= 4 ? 23 : 0) + (scan.version >= 5 ? 1 : 0));
        if (scan.version >= 4) page_work[static_cast<std::size_t>(t)] = tween;
        if (tweens) tweens->push_back(std::move(tween));
    }
    if (scan.version >= 4) read_assignment_tables(in,tables,page_work,static_cast<std::size_t>(tween_count),flags,next,block_targets,scan);
    return next;
}
void read_owned(ValueReader& in, PortableOwnedTextState* out, Scan& scan) {
    const auto selected = text(in,scan.limits.state.owned.max_name_bytes);
    scan.clock = optional64(in);
    if (out) { out->selected = selected; out->clock = scan.clock; }
    if (scan.version >= 4) {
        scan.next_tween = in.number(8); const auto random_state = in.number(8); scan.next_delay_table = in.number(8);
        if (!scan.next_tween || !scan.next_delay_table) invalid("portable text registry high-water state is invalid");
        if (out) { out->next_tween = scan.next_tween; out->delay_random_state = random_state; out->next_delay_table = scan.next_delay_table; }
    }
    scan.owned.add(16 + selected.size() + (scan.version >= 4 ? 24 : 0));
    const auto count = in.number(4); bound(count,scan.limits.state.owned.max_messages);
    if (!count) invalid("portable text wire lacks owning messages");
    scan.message_count = static_cast<std::size_t>(count);
    if (out) out->messages.reserve(scan.message_count);
    for (std::size_t i = 0; i < count; ++i) {
        PortableTextMessage message; message.owner = in.number(8);
        if (message.owner != i + 1) invalid("portable text wire owner IDs are not dense");
        auto& view = scan.messages[i]; view.named = in.boolean();
        if (view.named) {
            view.name = text(in,scan.limits.state.owned.max_name_bytes);
            for (std::size_t j = 0; j < i; ++j)
                if (scan.messages[j].named && scan.messages[j].name == view.name) invalid("duplicate portable text owner name");
            ++scan.named_count; if (out) message.name = std::string(view.name);
        }
        message.prepared = in.boolean(); message.cursor = static_cast<std::uint32_t>(in.number(4));
        view.glyphs = message.next_glyph_id = static_cast<std::uint32_t>(in.number(4));
        if (message.cursor > view.glyphs) invalid("portable text wire cursor exceeds its owner");
        bound(view.glyphs,scan.limits.state.owned.max_glyphs); message.clip = optional_rect(in);
        scan.owned.add(48 + view.name.size());
        (void)read_text_page(in,out ? &message.blocks : nullptr,out ? &message.tweens : nullptr,view.glyphs,!view.named,scan,
                             out ? &message.actual_blocks : nullptr,view.receivers_dirty,view.receivers_present,
                             out ? &message.delay_tables : nullptr,false);
        message.actual_blocks_dirty = view.receivers_dirty;
        if (scan.version >= 3) {
            view.generation = message.generation = in.number(8); view.outgoing = in.boolean(); scan.owned.add(9);
            if (view.outgoing) {
                PortableTextOutgoingPage page;
                page.prepared = in.boolean(); view.outgoing_generation = page.generation = in.number(8); page.clip = optional_rect(in);
                if (!view.generation || page.generation + 1 != view.generation) invalid("portable text outgoing generation relationship is invalid");
                scan.owned.add(16);
                view.outgoing_glyphs = read_text_page(in,out ? &page.blocks : nullptr,out ? &page.tweens : nullptr,{},false,scan,
                                                     out ? &page.actual_blocks : nullptr,view.outgoing_receivers_dirty,
                                                     view.outgoing_receivers_present,out ? &page.delay_tables : nullptr,true);
                page.actual_blocks_dirty = view.outgoing_receivers_dirty;
                if (out) message.outgoing = std::move(page);
            }
        }
        if (out) out->messages.push_back(std::move(message));
    }
    (void)scan.named(selected); (void)scan.named(""); scan.total.add(scan.owned.bytes);
}
char32_t codepoint(ValueReader& in) {
    // Existing observed-page values admit all char32_t bits. UTF-8 validation
    // belongs to a later configure input, not the archived value's wire type.
    return static_cast<char32_t>(in.number(4));
}
float observed_metric(ValueReader& in, bool nonnegative = false) {
    const auto value = finite_scalar(in);
    if (value < (nonnegative ? 0 : -1000000) || value > 1000000) invalid("portable observed metric exceeds its bound");
    return value;
}
// Mirror the existing Ready binary32 arithmetic, including its intermediate
// rounding and conditional checks, without creating an owning layout page.
float ready_add(float a, float b) { volatile float value = a + b; return value; }
float ready_subtract(float a, float b) { volatile float value = a - b; return value; }
float ready_multiply(float a, float b) { volatile float value = a * b; return value; }
float ready_divide(float a, float b) { volatile float value = a / b; return value; }
float ready_metric(double value, bool nonnegative = false) {
    if (!std::isfinite(value) || std::abs(value) > 1000000 || (nonnegative && value < 0))
        invalid("portable Ready derived metric exceeds its bound");
    return static_cast<float>(value);
}
struct ReadyAttributes { float width = 0, left = 0, top = 0, block_height = 0; std::string_view align; };
ReadyAttributes ready_attributes(const ReadyStyle& s, const TextPageGeometry& g) {
    if (std::fegetround() != FE_TONEAREST) invalid("portable unready observed layout requires FE_TONEAREST");
    ready_metric(g.width,true); ready_metric(g.height,true); ready_metric(g.line_spacing,true);
    ready_metric(g.origin.x); ready_metric(g.origin.y);
    const auto width = ready_metric(s.width ? double(*s.width) : g.width,true);
    const auto height = ready_metric(s.height ? double(*s.height) : g.height,true);
    if (width <= 0 || height <= 0) invalid("portable Ready requires positive dimensions");
    const auto top = ready_metric(s.space_top), middle = ready_metric(s.space_middle), bottom = ready_metric(s.space_bottom);
    const auto ruby = ready_add(ready_add(ready_add(top,float(s.ruby_size)),float(s.ruby_shadow)),ready_multiply(2,float(s.ruby_outline)));
    const auto main_y = ready_metric(ready_add(middle,ruby));
    const auto block_height = ready_metric(ready_add(bottom,ready_add(ready_add(ready_add(main_y,float(s.size)),
        float(s.shadow)),ready_multiply(2,float(s.outline)))),true);
    return {width,ready_metric(s.left ? double(*s.left) : g.origin.x),
        ready_metric(s.top ? double(*s.top) : g.origin.y),block_height,s.align};
}
void read_page(ValueReader& in, PortableContinuousTextPage* out, std::uint32_t glyphs, Scan& scan,
               const ReadyStyle& font, const TextPageGeometry& geometry, bool receivers_dirty, bool receivers_present) {
    // This is the layout revision, independent of its message Clear epoch.
    const auto generation = in.number(8), lines = in.number(4); bound(lines,1024);
    if (!lines) invalid("portable text wire page has no current line");
    Charge charge{16 * 1024 * 1024}; charge.add(16); std::bitset<2048> plain;
    if (out) { out->generation = generation; out->lines.clear(); out->lines.reserve(static_cast<std::size_t>(lines)); }
    for (std::uint64_t i = 0; i < lines; ++i) {
        ContinuousTextLine line; line.width = metric(in,false,true); line.height = metric(in,false,true);
        const auto cells = in.number(4); bound(cells,2048); charge.add(24 + static_cast<std::size_t>(cells) * 24);
        if (out) line.cells.reserve(static_cast<std::size_t>(cells));
        for (std::uint64_t c = 0; c < cells; ++c) {
            ContinuousTextCell cell; cell.id = static_cast<std::uint32_t>(in.number(4)); cell.x = metric(in); cell.height = metric(in,false,true);
            if (cell.id >= glyphs || plain.test(cell.id)) invalid("portable plain page has a bad glyph reference");
            plain.set(cell.id); if (out) line.cells.push_back(cell);
        }
        if (out) out->lines.push_back(std::move(line));
    }
    if (!in.boolean()) {
        if (scan.continuous && plain.count() != glyphs) invalid("portable plain page differs from its glyph owner");
        scan.total.add(charge.bytes); return;
    }
    if (scan.version >= 4 && glyphs && !receivers_dirty && !receivers_present)
        invalid("clean observed text lacks its actual Ready Block catalogue");
    if (out) out->observed.emplace();
    auto* observed = out ? &*out->observed : nullptr; charge.add(64);
    const auto height = observed_metric(in,true); const auto range = in.integer();
    const bool nest = in.boolean(), logical = in.boolean(), skip = in.boolean(), moving = in.boolean(), ready = in.boolean();
    ReadyAttributes attributes;
    if (!ready) attributes = ready_attributes(font,geometry);
    if (observed) {
        observed->completed_height = height; observed->indent_range = range; observed->indent_nest = nest;
        observed->logical_range = logical; observed->skip_prohibit_once = skip; observed->moving_head = moving; observed->ready = ready;
    }
    const auto widths = in.number(4); bound(widths,2048); charge.add(4 * static_cast<std::size_t>(widths));
    if (observed) { observed->indent_widths.clear(); observed->indent_widths.reserve(static_cast<std::size_t>(widths)); }
    for (std::uint64_t i = 0; i < widths; ++i) {
        const auto value = observed_metric(in,true); if (observed) observed->indent_widths.push_back(value);
    }
    const auto closers = in.number(4); bound(closers,2048); charge.add(4 * static_cast<std::size_t>(closers));
    if (closers != widths) invalid("portable indent stacks disagree");
    if (observed) { observed->indent_closers.clear(); observed->indent_closers.reserve(static_cast<std::size_t>(closers)); }
    for (std::uint64_t i = 0; i < closers; ++i) { const auto value = codepoint(in); if (observed) observed->indent_closers.push_back(value); }
    const auto pairs = in.number(4); bound(pairs,2048); charge.add(8 * static_cast<std::size_t>(pairs));
    char32_t previous = 0; bool first = true;
    if (observed) observed->indent_pairs.clear();
    for (std::uint64_t i = 0; i < pairs; ++i) {
        const auto key = codepoint(in), value = codepoint(in);
        if (!first && key <= previous) invalid("portable indent pairs are not strictly ordered");
        first = false; previous = key; if (observed) observed->indent_pairs.emplace(key,value);
    }
    for (unsigned kind = 0; kind < 3; ++kind) {
        const auto count = in.number(4); bound(count,2048); charge.add(4 * static_cast<std::size_t>(count));
        auto* set = observed ? (kind == 0 ? &observed->wordparts : kind == 1 ? &observed->head : &observed->foot) : nullptr;
        if (set) set->clear();
        first = true;
        for (std::uint64_t i = 0; i < count; ++i) {
            const auto value = codepoint(in);
            if (!first && value <= previous) invalid("portable observed set is not strictly ordered");
            first = false; previous = value; if (set) set->insert(value);
        }
    }
    const auto observed_lines = in.number(4); bound(observed_lines,1024);
    if (!observed_lines) invalid("portable observed page has no current line");
    if (observed) { observed->lines.clear(); observed->lines.reserve(static_cast<std::size_t>(observed_lines)); }
    std::size_t blocks = 0, cells = 0; std::bitset<2048> ids; float running_top = 0;
    for (std::uint64_t l = 0; l < observed_lines; ++l) {
        ObservedTextLine line; line.width = observed_metric(in,true); line.height = observed_metric(in,true);
        line.characters = static_cast<std::uint32_t>(in.number(4)); line.automatic = in.boolean(); charge.add(36);
        if (scan.version >= 2) {
            line.ready_origin_known = in.boolean(); line.ready_x = observed_metric(in); line.ready_y = observed_metric(in);
        }
        if (scan.version >= 3) {
            line.vertical = in.boolean(); line.ready_anchor_x = observed_metric(in); line.ready_anchor_y = observed_metric(in); charge.add(9);
        }
        const auto count = in.number(4); bound(count,2048 - blocks); blocks += static_cast<std::size_t>(count);
        const bool fix_last = !ready && l + 1 == observed_lines && count;
        const auto final_height = fix_last && line.height == 0 ? attributes.block_height : line.height;
        float fix_x = 0, gap = 0;
        if (fix_last) {
            if (attributes.align == "center") fix_x = ready_multiply(ready_subtract(attributes.width,line.width),0.5f);
            else if (attributes.align == "right") fix_x = ready_subtract(attributes.width,line.width);
            else if (attributes.align == "equalize" && count >= 2)
                gap = ready_divide(ready_subtract(attributes.width,line.width),float(count - 1));
        }
        const auto line_y = ready_add(attributes.top,running_top);
        if (observed) line.blocks.reserve(static_cast<std::size_t>(count));
        std::size_t characters = 0;
        for (std::uint64_t b = 0; b < count; ++b) {
            ObservedTextBlock block; block.width = observed_metric(in,true); block.height = observed_metric(in,true);
            block.main_y = observed_metric(in); block.x = observed_metric(in); block.y = observed_metric(in);
            const auto final_x = fix_last ? ready_metric(fix_x) : block.x;
            const auto final_y = fix_last ? ready_metric(ready_subtract(final_height,block.height)) : block.y;
            const auto block_x = ready_add(attributes.left,final_x), block_y = ready_add(line_y,final_y);
            if (fix_last) fix_x = ready_add(fix_x,ready_add(gap,block.width));
            block.flags = static_cast<unsigned>(in.number(4)); if (block.flags & ~31u) invalid("unknown portable observed block flags");
            const auto n = in.number(4); bound(n,2048 - cells); cells += static_cast<std::size_t>(n); characters += static_cast<std::size_t>(n);
            if ((block.flags & 16) && (n || block.width != 0)) invalid("portable observed missing block has characters/width");
            charge.add(48 + 12 * static_cast<std::size_t>(n)); if (observed) block.cells.reserve(static_cast<std::size_t>(n));
            for (std::uint64_t c = 0; c < n; ++c) {
                ObservedTextCell cell; cell.id = static_cast<std::uint32_t>(in.number(4));
                cell.advance = observed_metric(in); cell.local_x = observed_metric(in);
                if (cell.id >= glyphs || ids.test(cell.id)) invalid("portable observed page has a bad logical glyph ID");
                ids.set(cell.id); if (observed) block.cells.push_back(cell);
                if (!ready) {
                    ready_metric(ready_add(block_x,cell.local_x)); ready_metric(ready_add(block_y,block.main_y));
                }
            }
            if (scan.version >= 3) {
                block.ruby_y = observed_metric(in); const auto ruby_count = in.number(4); bound(ruby_count,2048 - cells);
                cells += static_cast<std::size_t>(ruby_count); charge.add(4 + 12 * static_cast<std::size_t>(ruby_count));
                if ((block.flags & 16) && ruby_count) invalid("portable missing block has ruby characters");
                if (observed) block.ruby_cells.reserve(static_cast<std::size_t>(ruby_count));
                for (std::uint64_t c = 0; c < ruby_count; ++c) {
                    ObservedTextCell cell; cell.id = static_cast<std::uint32_t>(in.number(4));
                    cell.advance = observed_metric(in); cell.local_x = observed_metric(in);
                    if (cell.id >= glyphs || ids.test(cell.id)) invalid("portable ruby page has a bad logical glyph ID");
                    ids.set(cell.id); if (observed) block.ruby_cells.push_back(cell);
                    if (!ready) {
                        ready_metric(ready_add(block_x,cell.local_x)); ready_metric(ready_add(block_y,block.ruby_y));
                    }
                }
            }
            if (observed) line.blocks.push_back(std::move(block));
        }
        if (characters != line.characters) invalid("portable observed line character count differs");
        if (observed) observed->lines.push_back(std::move(line));
        if (!ready) running_top = ready_metric(ready_add(running_top,final_height),true);
    }
    if (cells != glyphs) invalid("portable observed page differs from its glyph owner");
    scan.total.add(charge.bytes);
}
void read_body(ValueReader& in, PortableTextState* out, Scan& scan) {
    const auto font_version = scan.version >= 3 ? 2u : 1u;
    if (out) { out->version = scan.version; out->fonts.version = font_version; }
    read_owned(in,out ? &out->text : nullptr,scan);
    TextPageGeometry geometry;
    geometry.width = metric(in,true); geometry.height = metric(in,true); geometry.line_spacing = metric(in);
    geometry.origin = {metric(in),metric(in)};
    const auto mode = static_cast<PortableTextLayoutMode>(in.number(1));
    if (mode > PortableTextLayoutMode::selector) invalid("unknown portable text layout mode");
    scan.continuous = mode == PortableTextLayoutMode::resolver || mode == PortableTextLayoutMode::selector;
    if (out) { out->geometry = geometry; out->layout_mode = mode; }
    scan.total.add(64);
    const auto stack_count = in.number(4); bound(stack_count,scan.limits.state.max_stack);
    std::size_t stack_bytes = 0; if (out) out->stack.reserve(static_cast<std::size_t>(stack_count));
    for (std::uint64_t i = 0; i < stack_count; ++i) {
        const auto name = text(in,scan.limits.state.owned.max_name_bytes); (void)scan.named(name);
        if (name.size() > scan.limits.state.max_stack_bytes - stack_bytes) throw std::length_error("portable selection stack byte budget exceeded");
        stack_bytes += name.size(); scan.total.add(4 + name.size()); if (out) out->stack.emplace_back(name);
    }
    std::size_t style_bytes = 0;
    auto defaults = style(in,out != nullptr,style_bytes,nullptr,nullptr,font_version); scan.fonts.add(style_bytes);
    if (out) out->fonts.defaults = std::move(defaults);
    const auto font_messages = in.number(4); bound(font_messages,FontState::maximum_messages);
    if (font_messages != scan.named_count) invalid("portable named owners and font stacks disagree");
    std::string_view previous; bool first = true;
    for (std::uint64_t i = 0; i < font_messages; ++i) {
        const auto name = text(in,256); ordered(name,previous,first); const auto owner = scan.named(name); scan.fonts.add(8 + name.size());
        PortableFontStacks stacks;
        for (unsigned kind = 0; kind < 2; ++kind) {
            const auto count = in.number(4); bound(count,256); if (!count) invalid("portable font stack lacks its floor");
            auto& stack = kind ? stacks.page_start : stacks.active;
            if (out) stack.reserve(static_cast<std::size_t>(count));
            for (std::uint64_t f = 0; f < count; ++f) {
                std::string_view align;
                auto font = style(in,out != nullptr,style_bytes,nullptr,&align,font_version); scan.fonts.add(style_bytes);
                if (!kind) scan.messages[owner].active = ReadyStyle(font,align);
                if (out) stack.push_back(std::move(font));
            }
        }
        if (out) out->fonts.messages.emplace(std::string(name),std::move(stacks));
    }
    scan.total.add(scan.fonts.bytes);
    const auto archive_version = static_cast<std::uint32_t>(in.number(4));
    const auto identity = text(in,1024); const auto face_index = static_cast<std::uint32_t>(in.number(4));
    const auto faces = in.number(4); bound(faces,64);
    if (archive_version != 1 && archive_version != PortableFontArchive::current_version)
        invalid("unsupported portable text font archive/version/profile/index");
    if (archive_version == 1 && faces)
        invalid("legacy v1 font faces/backends cannot be restored");
    if (face_index > 65535
        || (identity.empty() && (faces || mode == PortableTextLayoutMode::selector)))
        invalid("unsupported portable text font archive/version/profile/index");
    Charge encoded{128 * 1024 * 1024}; scan.total.add(16 + identity.size());
    if (out) {
        out->font_archive.version = PortableFontArchive::current_version; out->font_archive.backend_identity = identity;
        out->font_archive.face_index = face_index; out->font_archive.faces.reserve(static_cast<std::size_t>(faces));
    }
    for (std::uint64_t i = 0; i < faces; ++i) {
        const auto id = static_cast<std::uint32_t>(in.number(4)); const auto source = text(in,1024);
        const auto bytes = in.number(8); const auto sha1 = in.take(40);
        if (id != i + 1 || source.empty() || !bytes || bytes > 32 * 1024 * 1024
            || sha1.find_first_not_of("0123456789abcdef") != sha1.npos)
            invalid("portable font face has invalid resource metadata");
        encoded.add(static_cast<std::size_t>(bytes)); scan.total.add(56 + source.size());
        if (out) out->font_archive.faces.push_back({id,std::string(source),bytes,std::string(sha1)});
    }
    const auto backends = in.number(4);
    if (archive_version == 1 && backends)
        invalid("legacy v1 font faces/backends cannot be restored");
    bound(backends,scan.named_count);
    if ((faces || backends) && mode != PortableTextLayoutMode::selector) invalid("portable actual font state lacks its selector");
    std::bitset<65> used_faces; first = true;
    for (std::uint64_t i = 0; i < backends; ++i) {
        const auto name = text(in,256); ordered(name,previous,first); (void)scan.named(name);
        const auto requested = text(in,1024), active = text(in,1024);
        const auto size = static_cast<unsigned>(in.number(4)), font = static_cast<std::uint32_t>(in.number(4));
        const auto missing = in.boolean();
        const auto requested_flags = static_cast<unsigned>(in.number(1));
        const auto active_size = static_cast<unsigned>(in.number(4)), active_flags = static_cast<unsigned>(in.number(1));
        if (!size || size > 512 || font > faces || identity.empty() || (!font && (!missing || !active.empty()))
            || (!missing && active != requested) || requested_flags > 3
            || (font && (!active_size || active_size > 512 || active_flags > 3))
            || (!font && (active_size || active_flags))) invalid("portable actual font requested/active/missing state is invalid");
        if (font) used_faces.set(font);
        scan.total.add(30 + name.size() + requested.size() + active.size());
        if (out) out->backends.emplace(std::string(name),PortableFontSelection{std::string(requested),std::string(active),size,font,missing,requested_flags,active_size,active_flags});
    }
    if (used_faces.count() != faces) invalid("portable font archive has unused face records");
    const auto pages = in.number(4); bound(pages,scan.named_count);
    if (pages != scan.named_count) invalid("portable named owners and pages disagree");
    first = true;
    for (std::uint64_t i = 0; i < pages; ++i) {
        const auto name = text(in,256); ordered(name,previous,first); const auto owner = scan.named(name);
        scan.total.add(8 + name.size()); std::optional<PortableContinuousTextPage> value;
        if (out) value.emplace();
        read_page(in,out ? &*value : nullptr,scan.messages[owner].glyphs,scan,scan.messages[owner].active,geometry,
                  scan.messages[owner].receivers_dirty,scan.messages[owner].receivers_present);
        if (out) out->pages.emplace(std::string(name),std::move(*value));
    }
    const auto layered = in.number(4); bound(layered,scan.named_count);
    if (layered != scan.named_count) invalid("portable named owners and layered flags disagree");
    first = true;
    for (std::uint64_t i = 0; i < layered; ++i) {
        const auto name = text(in,256); ordered(name,previous,first); (void)scan.named(name); const auto value = in.boolean();
        if (out) out->layered.emplace(std::string(name),value);
    }
    const auto configurations = in.number(4); bound(configurations,scan.named_count); first = true;
    for (std::uint64_t i = 0; i < configurations; ++i) {
        const auto name = text(in,256); ordered(name,previous,first); (void)scan.named(name); scan.total.add(16 + name.size());
        std::array<std::vector<TextAlphaTween>,4> tables;
        for (unsigned kind = 0; kind < 4; ++kind) {
            const auto count = in.number(4); bound(count,8); if (out) tables[kind].reserve(static_cast<std::size_t>(count));
            for (std::uint64_t t = 0; t < count; ++t) {
                TextAlphaTween spec; spec.delta = in.real(); spec.duration = static_cast<std::uint32_t>(in.number(4));
                spec.glyph_delay = static_cast<std::uint32_t>(in.number(4)); spec.direction = static_cast<TextAlphaDirection>(in.number(1));
                spec.observed_float_alpha = in.boolean();
                if (scan.version >= 3) spec.property = static_cast<TextTweenProperty>(in.number(1));
                if (scan.version >= 4) {
                    spec.ease = static_cast<TextTweenEase>(in.number(4)); spec.yoyo = in.integer();
                    spec.entire_block = in.boolean(); spec.random_delay = in.boolean();
                    if (static_cast<unsigned>(spec.ease) > 31 || spec.yoyo < -1)
                        invalid("portable scetween GeneralEase configuration is invalid");
                }
                if (spec.property > TextTweenProperty::rotate || !spec.observed_float_alpha
                    || (scan.version < 3 && (spec.delta != 0 && spec.delta != -1))
                    || !std::isfinite(spec.delta) || std::abs(spec.delta) > 1000000
                    || spec.duration > INT32_MAX || spec.glyph_delay > INT32_MAX
                    || spec.direction != ((kind == 1 || kind == 3) ? TextAlphaDirection::to_offset : TextAlphaDirection::from_offset))
                    invalid("unsupported portable text transition configuration");
                scan.total.add(24 + (scan.version >= 3 ? 1 : 0) + (scan.version >= 4 ? 10 : 0));
                if (out) tables[kind].push_back(spec);
            }
        }
        if (out) out->tween_configuration.emplace(std::string(name),std::move(tables));
    }
    const auto retained = in.number(4); bound(retained,scan.message_count - scan.named_count);
    if (retained != scan.message_count - scan.named_count) invalid("portable retained owners and layouts disagree");
    PortableTextOwnerId prior_owner = 0;
    for (std::uint64_t i = 0; i < retained; ++i) {
        const auto owner = in.number(8);
        if (!owner || owner <= prior_owner || owner > scan.message_count || scan.messages[owner - 1].named)
            invalid("portable retained layout refers to a missing/duplicate/named owner");
        prior_owner = owner; std::size_t retained_bytes = 0;
        std::string_view align;
        auto font = style(in,out != nullptr,style_bytes,&retained_bytes,&align,font_version); scan.total.add(retained_bytes);
        std::optional<PortableContinuousTextPage> value; if (out) value.emplace();
        read_page(in,out ? &*value : nullptr,scan.messages[owner - 1].glyphs,scan,ReadyStyle(font,align),geometry,
                  scan.messages[owner - 1].receivers_dirty,scan.messages[owner - 1].receivers_present);
        if (out) out->retained_layouts.emplace(owner,PortableRetainedTextLayout{std::move(*value),std::move(font)});
    }
    if (scan.version >= 3) {
        const auto count = in.number(4); bound(count,scan.message_count);
        std::size_t expected = 0;
        for (std::size_t i = 0; i < scan.message_count; ++i) expected += scan.messages[i].outgoing;
        if (count != expected) invalid("portable outgoing text owners and layout catalog disagree");
        prior_owner = 0;
        for (std::uint64_t i = 0; i < count; ++i) {
            const auto owner = in.number(8);
            if (!owner || owner <= prior_owner || owner > scan.message_count || !scan.messages[owner - 1].outgoing)
                invalid("portable outgoing layout has a bad actual owner reference");
            prior_owner = owner; std::size_t retained_bytes = 0; std::string_view align;
            auto font = style(in,out != nullptr,style_bytes,&retained_bytes,&align,font_version); scan.total.add(retained_bytes);
            std::optional<PortableContinuousTextPage> value; if (out) value.emplace();
            const auto& view = scan.messages[owner - 1];
            read_page(in,out ? &*value : nullptr,view.outgoing_glyphs,scan,ReadyStyle(font,align),geometry,
                      view.outgoing_receivers_dirty,view.outgoing_receivers_present);
            if (out) out->outgoing_layouts.emplace(owner,PortableRetainedTextLayout{std::move(*value),std::move(font)});
        }
    }
    if (scan.version >= 6) {
        const auto next_link = in.number(8); if (!next_link) invalid("portable Link high water is zero");
        if (out) out->next_link = next_link;
        const auto groups = in.number(4); bound(groups,scan.message_count);
        constexpr std::size_t link_bytes = 2 * 1024 * 1024;
        constexpr std::size_t maximum_links = std::min(FontState::maximum_messages * 256, link_bytes / 256);
        std::array<TextLinkId,maximum_links> identities{}; std::size_t identity_count = 0;
        Charge link_charge{link_bytes}; prior_owner = 0;
        for (std::uint64_t group = 0; group < groups; ++group) {
            const auto owner = in.number(8), count = in.number(4); bound(count,256);
            if (!owner || owner <= prior_owner || owner > scan.message_count || !count)
                invalid("portable Link group has no actual owner or is not canonical");
            prior_owner = owner; TextLinkId previous = 0;
            std::vector<PortableTextLink>* values = out ? &out->links[owner] : nullptr;
            if (values) values->reserve(static_cast<std::size_t>(count));
            for (std::uint64_t i = 0; i < count; ++i) {
                PortableTextLink link; link.id = in.number(8);
                if (!link.id || link.id <= previous || link.id >= next_link)
                    invalid("portable Link identity is outside its actual high water/order");
                if (identity_count == identities.size()) throw std::length_error("portable Link metadata budget exceeded");
                identities[identity_count++] = link.id; previous = link.id;
                const auto producer = closed_link_tag(in,values ? &link.event : nullptr);
                link.enabled = in.boolean(); link.hovered = in.boolean(); link.square = in.boolean();
                for (auto& color : link.colors) color = static_cast<std::uint32_t>(in.number(4));
                if (link.square != producer.square || (link.square && link.colors != std::array<std::uint32_t,3>{}))
                    invalid("portable Link kind/configuration disagrees with its producer");
                const auto characters = in.number(4); bound(characters,scan.limits.state.owned.max_glyphs);
                link_charge.add(256 + producer.bytes + static_cast<std::size_t>(characters) * 4);
                if (values) link.characters.reserve(static_cast<std::size_t>(characters));
                std::uint32_t previous_character = 0;
                for (std::uint64_t c = 0; c < characters; ++c) {
                    const auto character = static_cast<std::uint32_t>(in.number(4));
                    if (character >= scan.messages[owner - 1].glyphs || (c && character <= previous_character))
                        invalid("portable Link refers to a stale or unordered CURRENT Character");
                    previous_character = character; if (values) link.characters.push_back(character);
                }
                if (values) values->push_back(std::move(link));
            }
        }
        std::sort(identities.begin(),identities.begin() + identity_count);
        if (std::adjacent_find(identities.begin(),identities.begin() + identity_count) != identities.begin() + identity_count)
            invalid("portable Link identities alias across actual owners");
        scan.total.add(link_charge.bytes);
    }
    if (in.remaining()) invalid("portable text wire has trailing bytes");
}
std::uint32_t header(ValueReader& in) {
    if (in.take(8) != magic) invalid("unsupported portable text wire magic");
    const auto format = in.number(4);
    if (!format || format > wire_version) invalid("unsupported portable text wire version");
    const auto bytes = in.number(8);
    if (in.number(4) != format || in.number(4) != 0 || bytes != in.remaining())
        invalid("portable text wire state version/flags/body extent is invalid");
    return static_cast<std::uint32_t>(format);
}
} // namespace
std::string encode_portable_text_state(const PortableTextState& state, const PortableImages& catalog, PortableTextWireLimits limits) {
    limits_valid(limits); (void)portable_text_payload_bytes(state,catalog,limits.state,limits.images);
    if (limits.wire_bytes < header_bytes) throw std::length_error("portable text wire header exceeds budget");
    portable_detail::ValueSize sized(limits.wire_bytes - header_bytes); body(sized,state);
    portable_detail::ValueWriter out(header_bytes + sized.size());
    for (unsigned char byte : magic) out.number(byte,1);
    out.number(state.version,4); out.number(sized.size(),8); out.number(state.version,4); out.number(0,4); body(out,state);
    auto bytes = std::move(out).finish();
    // The scanner also checks canonical collection order and typed ranges that
    // are wire-specific. No large font/layout DTO is constructed for this pass.
    ValueReader scan(bytes); const auto version = header(scan);
    Scan context(catalog,limits,version); read_body(scan,nullptr,context);
    return bytes;
}
PortableTextState decode_portable_text_state(std::string_view bytes, const PortableImages& catalog, PortableTextWireLimits limits) {
    limits_valid(limits); bound(bytes.size(),limits.wire_bytes);
    ValueReader scan(bytes); const auto version = header(scan); (void)portable_image_payload_bytes(catalog,limits.images);
    Scan preflight(catalog,limits,version); read_body(scan,nullptr,preflight);
    ValueReader read(bytes); const auto owning_version = header(read);
    Scan owning(catalog,limits,owning_version); PortableTextState result;
    read_body(read,&result,owning); (void)portable_text_payload_bytes(result,catalog,limits.state,limits.images);
    return result;
}
} // namespace selenis
