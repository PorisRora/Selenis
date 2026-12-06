#include "decimal_chars.hpp"
#include "immutable_scene_envelope.hpp"
// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/command_policy.hpp"
#include "selenis/text_layers.hpp"
#include "selenis/font_layout.hpp"
#include "selenis/observed_font_layout.hpp"
#include "selenis/image_loader.hpp"
#include "selenis/layer_tree.hpp"
#include "selenis/portable_text.hpp"
#include "selenis/portable_font.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <cfenv>
#include <cmath>
#include <map>
#include <set>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace selenis {
namespace {
std::vector<TextBlockLayout> actual_block_layouts(const ObservedTextPage& page) {
    if (!page.ready) throw std::logic_error("actual Block production requires real Ready");
    std::vector<TextBlockLayout> result;
    for (const auto& line : page.lines) {
        if (!line.ready_origin_known) throw std::logic_error("actual Block lacks Ready line origin");
        for (const auto& block : line.blocks) {
            TextBlockLayout layout; layout.id = std::uint32_t(result.size());
            layout.origin = {block.x, block.y};
            layout.absolute_origin = {float(line.ready_x + block.x), float(line.ready_y + block.y)};
            layout.width = block.width; layout.height = block.height;
            for (const auto& cell : block.cells) layout.characters.push_back(cell.id);
            for (const auto& cell : block.ruby_cells) layout.characters.push_back(cell.id);
            result.push_back(std::move(layout));
        }
    }
    return result;
}
struct Guard {
    bool& busy;
    explicit Guard(bool& value, bool reserved = false) : busy(value) {
        if (busy) throw std::logic_error("text layers mutation cannot reenter");
        if (reserved) throw std::logic_error("text layers mutation during staged clear is unsupported");
        busy = true;
    }
    ~Guard() { busy = false; }
};
struct RetainedTextLayout {
    ContinuousTextPage page;
    FontStyle font;
};
struct WaitIconBinding {
    TextWaitIconLink link;
    ObservedWaitIconPlacement placement;
    std::optional<std::uint32_t> first_character;
};
static_assert(64 * 1024 / sizeof(WaitIconBinding) >= FontState::maximum_messages);
struct OutgoingTextLayout {
    ContinuousTextPage page;
    FontStyle font;
    std::optional<WaitIconBinding> wait_icon;
};
using ActualCloneBlocks = std::map<TextPagePhase, std::vector<std::vector<std::uint32_t>>>;
void capture_clone_blocks(ActualCloneBlocks& result, const ContinuousTextPage& page, TextPagePhase phase) {
    if (!page.observed) return; // The plain provider uses its real append blocks.
    auto& blocks = result[phase];
    for (const auto& line : page.observed->lines) for (const auto& block : line.blocks) {
        blocks.emplace_back();
        for (const auto& cell : block.cells) blocks.back().push_back(cell.id);
        for (const auto& cell : block.ruby_cells) blocks.back().push_back(cell.id);
    }
}
std::size_t clone_wait_block(const ContinuousTextPage& page, const WaitIconBinding& wait) {
    if (!page.observed) throw std::logic_error("Text clone wait lacks its actual observed Block");
    std::size_t ordinal = 0;
    for (std::size_t line = 0; line < page.observed->lines.size(); ++line)
        for (std::size_t block = 0; block < page.observed->lines[line].blocks.size(); ++block, ++ordinal) {
            const auto& cells = page.observed->lines[line].blocks[block].cells;
            if (wait.first_character) {
                if (!cells.empty() && cells.front().id == *wait.first_character) return ordinal;
            } else if (line == wait.placement.line_index && block == wait.placement.block_index && cells.empty())
                return ordinal;
        }
    throw std::logic_error("Text clone wait's actual Block was retired");
}
struct RubyCollection { std::string data, annotation; };
struct LinkState {
    TextLinkInfo info;
    bool square = false;
    std::array<std::uint32_t, 3> colors{};
    std::shared_ptr<const TextLinkCallbacks> callbacks;
};
struct LinkPage {
    std::vector<LinkState> links;
    std::optional<std::size_t> collecting;
};
// A selection transaction changes only some configuration tables. Immutable
// readers and undo tokens may retain the other tables across publication.
template<class T> class SelectionTable {
public:
    const T& read() const noexcept {
        static const T empty;
        return value_ ? *value_ : empty;
    }
    T& edit() {
        if (!value_) value_ = std::make_shared<T>();
        else if (!value_.unique()) value_ = std::make_shared<T>(*value_);
        return *value_;
    }
private:
    std::shared_ptr<T> value_;
};
// Selection snapshots keep their ordered page directory and individual
// layouts until a writer needs them. Read traversal retains lexical order.
class NamedTextPages {
    using Row=std::pair<const std::string,ContinuousTextPage>;
    using Rows=std::vector<std::shared_ptr<Row>>;
    std::shared_ptr<Rows> rows_;
    const Rows& rows() const noexcept {
        static const Rows empty;
        return rows_ ? *rows_ : empty;
    }
    Rows& writable_rows() {
        if (!rows_) rows_=std::make_shared<Rows>();
        else if (!rows_.unique()) rows_=std::make_shared<Rows>(*rows_);
        return *rows_;
    }
    std::size_t position(std::string_view name) const {
        const auto& table=rows();
        const auto it=std::lower_bound(table.begin(),table.end(),name,
            [](const auto& row,std::string_view key) { return row->first<key; });
        return static_cast<std::size_t>(it-table.begin());
    }
public:
    class Iterator {
        Rows::const_iterator it_;
    public:
        explicit Iterator(Rows::const_iterator it):it_(it) {}
        const Row& operator*() const noexcept { return **it_; }
        const Row* operator->() const noexcept { return it_->get(); }
        Iterator& operator++() noexcept { ++it_;return *this; }
        bool operator==(Iterator other) const noexcept { return it_==other.it_; }
        bool operator!=(Iterator other) const noexcept { return it_!=other.it_; }
    };
    Iterator begin() const noexcept { return Iterator(rows().begin()); }
    Iterator end() const noexcept { return Iterator(rows().end()); }
    Iterator find(std::string_view name) const {
        const auto index=position(name);
        return index==rows().size() || rows()[index]->first!=name ? end() : Iterator(rows().begin()+index);
    }
    std::size_t count(std::string_view name) const { return find(name)!=end(); }
    const ContinuousTextPage& at(std::string_view name) const {
        const auto row=find(name);
        if (row==end()) throw std::out_of_range("unknown named text page");
        return row->second;
    }
    ContinuousTextPage& edit_page(std::string_view name) {
        const auto index=position(name);
        if (index==rows().size() || rows()[index]->first!=name)
            throw std::out_of_range("unknown named text page");
        auto& row=writable_rows()[index];
        if (!row.unique()) row=std::make_shared<Row>(*row);
        return row->second;
    }
    void emplace(std::string name,ContinuousTextPage page={}) {
        const auto index=position(name);
        if (index<rows().size() && rows()[index]->first==name) return;
        auto entry=std::make_shared<Row>(std::move(name),std::move(page));
        auto& table=writable_rows();
        table.insert(table.begin()+index,std::move(entry));
    }
    std::size_t directory_bytes() const noexcept {
        // Keep the historical logical directory admission; charge extra
        // pointer capacity and reference control storage when larger.
        using Previous=std::map<std::string,ContinuousTextPage,std::less<>>;
        const auto legacy=sizeof(Previous)+rows().size()*3*sizeof(void*);
        const auto allocated=sizeof(Rows)+2*sizeof(void*)+rows().capacity()*sizeof(Rows::value_type)
            +rows().size()*2*sizeof(void*);
        return std::max(legacy,allocated);
    }
};
struct SelectionState {
    explicit SelectionState(FontStyle fresh = {}) : font_bank(std::make_shared<FontState>(std::move(fresh))) {}
    const FontState& fonts() const noexcept { return *font_bank; }
    FontState& edit_fonts() {
        if (!font_bank.unique()) font_bank = std::make_shared<FontState>(*font_bank);
        return *font_bank;
    }
    void ensure_font_message(std::string_view name) {
        if (fonts().stack(name).empty()) edit_fonts().ensure_message(name);
    }
    std::vector<std::string> stack;
    std::shared_ptr<FontState> font_bank;
    NamedTextPages pages;
    SelectionTable<std::map<std::string, FontBackendSelection, std::less<>>> backends;
    SelectionTable<std::map<std::string, bool, std::less<>>> layered;
    SelectionTable<TextTweenBanks> tweens;
    SelectionTable<TextTweenBankPresence> tween_presence;
    std::map<TextOwnerId, RetainedTextLayout> retained_layouts;
    std::map<TextOwnerId, WaitIconBinding> wait_icons;
    std::map<TextOwnerId, OutgoingTextLayout> outgoing_layouts;
    std::optional<RubyCollection> ruby;
    std::map<TextOwnerId, LinkPage> links;
    std::set<std::string, std::less<>> empty_providers;
};
void prune_retired_layouts(SelectionState& state, const OwnedTextTimeline& text) noexcept {
    for (auto it = state.retained_layouts.begin(); it != state.retained_layouts.end();)
        if (!text.contains_owner(it->first)) it = state.retained_layouts.erase(it);
        else ++it;
    for (auto it = state.wait_icons.begin(); it != state.wait_icons.end();)
        if (!text.contains_owner(it->first)) it = state.wait_icons.erase(it);
        else ++it;
    for (auto it = state.outgoing_layouts.begin(); it != state.outgoing_layouts.end();)
        if (!text.contains_owner(it->first) || !text.owner_has_outgoing_page(it->first))
            it = state.outgoing_layouts.erase(it);
        else ++it;
    for (auto it = state.links.begin(); it != state.links.end();)
        if (!text.contains_owner(it->first)) it = state.links.erase(it);
        else ++it;
}
void link_budget(const SelectionState& state, const TextLayersLimits& limits) {
    std::size_t bytes = 0, count = 0;
    for (const auto& page : state.links) {
        if (++count > limits.owned.max_messages) throw std::length_error("link owner budget exceeded");
        if (page.second.links.size() > 256) throw std::length_error("link count exceeds 256 per owner");
        for (const auto& link : page.second.links) {
            bytes += sizeof(LinkState) + validate_tag(link.info.event)
                + link.info.characters.capacity() * sizeof(std::uint32_t);
            if (link.callbacks) {
                constexpr std::size_t maximum = 2 * 1024 * 1024;
                for (const auto* callback : {&link.callbacks->click, &link.callbacks->rollover, &link.callbacks->rollout}) {
                    if (bytes > maximum) throw std::length_error("text link metadata budget exceeded");
                    bytes += callback->payload_bytes(maximum - bytes);
                }
            }
            if (bytes > 2 * 1024 * 1024 || link.info.characters.size() > limits.owned.max_glyphs)
                throw std::length_error("text link metadata budget exceeded");
        }
    }
}
std::uint32_t link_color(const ScriptTag& tag, const char* name) {
    const auto field = tag.parameters.find(name);
    if (field == tag.parameters.end() || field->second.empty()) return 0;
    auto source = std::string_view(field->second);
    if (source.size() >= 2 && source[0] == '0' && (source[1] == 'x' || source[1] == 'X')) source.remove_prefix(2);
    std::uint32_t result = 0;
    const auto parsed = std::from_chars(source.data(), source.data() + source.size(), result, 16);
    if (source.empty() || parsed.ec != std::errc{} || parsed.ptr != source.data() + source.size())
        throw std::invalid_argument("link color requires a bounded hexadecimal word");
    return result;
}
TextFontResolver link_font_resolver(TextFontResolver resolver, const LinkPage* page, bool ruby = false) {
    if (!page || !page->collecting) return resolver;
    const auto link = page->links.at(*page->collecting);
    return [resolver = std::move(resolver), link, ruby](char32_t code, const FontStyle& font) {
        auto result = resolver(code, font);
        if (result.missing_resource) return result;
        if (link.square) {
            const auto advance = static_cast<float>(result.glyph.advance);
            const auto width = static_cast<int>(static_cast<float>(advance + (advance > 0 ? font.layout.kerning : 0)));
            const auto leading = ruby ? font.layout.space_top.value_or(0) : font.layout.space_middle.value_or(0);
            const auto trailing = ruby ? 0 : font.layout.space_bottom.value_or(0);
            const auto height = leading + trailing + int(font.size + font.shadow + font.outline * 2);
            if (width > 0 && height > 0) result.emphasis_solid = FloatRect{0, -double(leading), double(width), double(height)};
            result.emphasis_tint = Color{};
        } else if (!result.advance_only) {
            auto highlighted = font;
            highlighted.color = link.colors[0]; highlighted.shadow_color = link.colors[1]; highlighted.outline_color = link.colors[2];
            auto alternative = resolver(code, highlighted);
            if (alternative.missing_resource || alternative.advance_only)
                throw std::logic_error("color link requires a real alternate glyph from the selected font");
            result.emphasis_glyph = std::move(alternative.glyph);
            result.emphasis_tint = alternative.color_baked ? Color{}
                : Color{double((highlighted.color >> 16) & 255) / 255,
                    double((highlighted.color >> 8) & 255) / 255, double(highlighted.color & 255) / 255, 1};
        }
        return result;
    };
}
TextFontBlockSelector staged_font_blocks(const TextFontSelector& selector,
        FontBackendSelection& destination, const LinkPage* links) {
    return [&selector, &destination, links](const FontStyle& style) {
        auto candidate = std::make_shared<FontBackendSelection>(destination);
        auto result = selector(style, *candidate);
        if (result.initialized && !result.resolve)
            throw std::invalid_argument("initialized font selection has no resolver");
        auto resolve = link_font_resolver(std::move(result.resolve), links);
        result.resolve = [candidate, resolve = std::move(resolve)](char32_t code, const FontStyle& font) {
            return resolve(code, font);
        };
        result.accept = [&destination, candidate, accept = std::move(result.accept)] {
            if (accept) accept();
            destination = std::move(*candidate);
        };
        return result;
    };
}
void append_link_characters(SelectionState& state, TextOwnerId owner,
        std::uint32_t first, std::size_t count, const TextLayersLimits& limits) {
    const auto page = state.links.find(owner);
    if (page == state.links.end() || !page->second.collecting) return;
    auto& characters = page->second.links.at(*page->second.collecting).info.characters;
    for (std::size_t i = 0; i < count; ++i) characters.push_back(first + std::uint32_t(i));
    link_budget(state, limits);
}
bool detach_wait(SelectionState& state, TextOwnerId owner, const TextWaitIconHolder* holder = nullptr) {
    bool detached = false;
    const auto current = state.wait_icons.find(owner);
    if (current != state.wait_icons.end() && (!holder || current->second.link.holder.get() == holder)) {
        state.wait_icons.erase(current); detached = true;
    }
    const auto outgoing = state.outgoing_layouts.find(owner);
    if (outgoing != state.outgoing_layouts.end() && outgoing->second.wait_icon
        && (!holder || outgoing->second.wait_icon->link.holder.get() == holder)) {
        outgoing->second.wait_icon.reset(); detached = true;
    }
    return detached;
}
void wait_budget(const SelectionState& state, const TextLayersLimits& limits) {
    std::size_t links = state.wait_icons.size();
    for (const auto& row : state.outgoing_layouts) links += row.second.wait_icon ? 1 : 0;
    if (links > limits.owned.max_messages || links > 64 * 1024 / sizeof(WaitIconBinding))
        throw std::length_error("wait icon link metadata exceeds project bounds");
}
std::size_t outgoing_budget(const SelectionState& state, std::size_t owned_payload,
        const TextLayersLimits& limits, bool inventory_all = false) {
    const auto initial_owned_payload = owned_payload;
    const auto charge = [&](std::size_t amount) {
        if (owned_payload > limits.owned.max_payload_bytes || amount > limits.owned.max_payload_bytes - owned_payload)
            throw std::length_error("outgoing text layout payload budget exceeded");
        owned_payload += amount;
    };
    const auto array = [&](std::size_t count, std::size_t size) {
        if (count > limits.owned.max_payload_bytes / size)
            throw std::length_error("outgoing text layout payload budget exceeded");
        charge(count * size);
    };
    const auto layout_bytes = [&](const auto& layout, bool include_font = true) {
        if (include_font) {
            charge(layout.font.face.capacity()); charge(layout.font.ruby_face.capacity());
            if (layout.font.layout.align) charge(layout.font.layout.align->capacity());
        }
        array(layout.page.lines.capacity(), sizeof(ContinuousTextLine));
        for (const auto& line : layout.page.lines) array(line.cells.capacity(), sizeof(ContinuousTextCell));
        if (layout.page.observed) {
            const auto& page = *layout.page.observed;
            charge(sizeof(ObservedTextPage));
            array(page.lines.capacity(), sizeof(ObservedTextLine));
            for (const auto& line : page.lines) {
                array(line.blocks.capacity(), sizeof(ObservedTextBlock));
                for (const auto& block : line.blocks) {
                    array(block.cells.capacity(), sizeof(ObservedTextCell));
                    array(block.ruby_cells.capacity(), sizeof(ObservedTextCell));
                }
            }
            array(page.indent_widths.capacity(), sizeof(float));
            array(page.indent_closers.capacity(), sizeof(char32_t));
            array(page.indent_pairs.size(), sizeof(std::pair<const char32_t, char32_t>) + 3 * sizeof(void*));
            for (const auto* values : {&page.wordparts, &page.head, &page.foot})
                array(values->size(), sizeof(char32_t) + 3 * sizeof(void*));
        }
    };
    if (inventory_all) {
        charge(sizeof(SelectionState));
        // Count an entire logical snapshot, including the separately owned tables.
        charge(sizeof(FontState));
        charge(state.pages.directory_bytes() + sizeof(state.backends.read()) +
               sizeof(state.layered.read()) + sizeof(state.tweens.read()) +
               sizeof(state.tween_presence.read()));
        array(state.stack.capacity(), sizeof(std::string));
        for (const auto& name : state.stack) charge(name.capacity());
        charge(state.fonts().byte_count());
        struct CurrentLayout { const ContinuousTextPage& page; const FontStyle& font; };
        for (const auto& row : state.pages) {
            charge(sizeof(row)); charge(row.first.capacity());
            layout_bytes(CurrentLayout{row.second, state.fonts().current(row.first)}, false);
        }
        for (const auto& row : state.layered.read()) {
            charge(sizeof(row) + 3 * sizeof(void*)); charge(row.first.capacity());
        }
        for (const auto& row : state.tweens.read()) {
            charge(sizeof(row) + 3 * sizeof(void*)); charge(row.first.capacity());
            for (const auto& values : row.second) array(values.capacity(), sizeof(TextAlphaTween));
        }
        for (const auto& row : state.tween_presence.read()) {
            charge(sizeof(row) + 3 * sizeof(void*)); charge(row.first.capacity());
        }
        for (const auto& row : state.backends.read()) {
            charge(sizeof(row) + 3 * sizeof(void*)); charge(row.first.capacity());
            const auto& value = row.second.snapshot();
            charge(value.requested_face.capacity()); charge(value.active_face.capacity());
        }
        for (const auto& value : state.empty_providers) {
            charge(sizeof(value) + 3 * sizeof(void*)); charge(value.capacity());
        }
        if (state.ruby) { charge(state.ruby->data.capacity()); charge(state.ruby->annotation.capacity()); }
        for (const auto& row : state.links) {
            charge(sizeof(row) + 3 * sizeof(void*));
            array(row.second.links.capacity(), sizeof(LinkState));
            for (const auto& link : row.second.links) {
                charge(validate_tag(link.info.event)); array(link.info.characters.capacity(), sizeof(std::uint32_t));
                if (link.callbacks) {
                    charge(sizeof(TextLinkCallbacks));
                    for (const auto* callback : {&link.callbacks->click, &link.callbacks->rollover, &link.callbacks->rollout})
                        charge(callback->payload_bytes(limits.owned.max_payload_bytes));
                }
            }
        }
    }
    // Actual map-held binding descriptors. External holder subtrees and
    // callback target graphs stay with their existing real owner ledgers.
    array(state.wait_icons.size(), sizeof(WaitIconBinding));
    for (const auto& row : state.retained_layouts) {
        charge(sizeof(RetainedTextLayout)); layout_bytes(row.second);
    }
    for (const auto& row : state.outgoing_layouts) {
        charge(sizeof(OutgoingTextLayout)); layout_bytes(row.second);
    }
    return owned_payload - initial_owned_payload;
}
bool only_linefeeds(std::string_view data) {
    for (std::size_t at = 0; at < data.size(); ++at) {
        if (data[at] == '\n') continue;
        if (data[at] == '\r' && at + 1 < data.size() && data[at + 1] == '\n') { ++at; continue; }
        return false;
    }
    return true;
}
bool empty_plain_page(const ContinuousTextPage& page) noexcept {
    return page.lines.size() == 1 && page.lines.front().cells.empty()
        && page.lines.front().width == 0 && page.lines.front().height == 0;
}
void pack_glyphs(PreparedTextBlock& block, bool guarded = false) {
    constexpr unsigned width = 2048, max_height = 8192;
    struct Crop { FontGlyph* glyph; unsigned x, y; };
    std::vector<Crop> crops;
    unsigned x = 0, y = 0, row = 0, used = 0;
    const auto place = [&](FontGlyph& glyph) {
        (void)font_glyph_node(glyph);
        const auto w = unsigned(glyph.source.width), h = unsigned(glyph.source.height);
        const auto pad = guarded ? 2u : 0u;
        if (w > width - pad || h > max_height - pad)
            throw std::length_error("generated glyph exceeds text atlas bounds");
        if (x + w + pad > width) { y += row; row = 0; x = 0; }
        if (y + h + pad > max_height) throw std::length_error("generated text atlas budget exceeded");
        crops.push_back({&glyph, x + pad / 2, y + pad / 2});
        x += w + pad; row = std::max(row, h + pad); used = std::max(used, x);
    };
    for (auto& item : block.glyphs) {
        if (!item.advance_only && !item.missing_font) place(item.glyph);
        if (item.emphasis_glyph) place(*item.emphasis_glyph);
    }
    if (crops.empty()) return;
    auto image = std::make_shared<RgbaImage>();
    image->width = used; image->height = y + row;
    image->pixels.resize(std::size_t(image->width) * image->height * 4);
    for (const auto& crop : crops) {
        auto& glyph = *crop.glyph;
        for (int row_at = 0; row_at < glyph.source.height; ++row_at) {
            const auto from = (std::size_t(glyph.source.y + row_at) * glyph.image->width + unsigned(glyph.source.x)) * 4;
            const auto to = (std::size_t(crop.y + unsigned(row_at)) * image->width + crop.x) * 4;
            std::copy_n(glyph.image->pixels.begin() + from, std::size_t(glyph.source.width) * 4, image->pixels.begin() + to);
        }
        if (guarded) {
            const auto w = unsigned(glyph.source.width), h = unsigned(glyph.source.height);
            for (unsigned at = 0; at < h; ++at) {
                const auto left = (std::size_t(crop.y + at) * image->width + crop.x - 1) * 4;
                const auto right = (std::size_t(crop.y + at) * image->width + crop.x + w) * 4;
                std::copy_n(image->pixels.begin() + left + 4, 4, image->pixels.begin() + left);
                std::copy_n(image->pixels.begin() + right - 4, 4, image->pixels.begin() + right);
            }
            // Copy the padded row after both columns, retaining all four corners.
            const auto row_bytes = std::size_t(w + 2) * 4;
            const auto first = (std::size_t(crop.y) * image->width + crop.x - 1) * 4;
            const auto top = first - std::size_t(image->width) * 4;
            const auto last = (std::size_t(crop.y + h - 1) * image->width + crop.x - 1) * 4;
            std::copy_n(image->pixels.begin() + first, row_bytes, image->pixels.begin() + top);
            std::copy_n(image->pixels.begin() + last, row_bytes,
                        image->pixels.begin() + last + std::size_t(image->width) * 4);
        }
        glyph.source.x = int(crop.x); glyph.source.y = int(crop.y);
    }
    seal_immutable_rgba(image);
    for (const auto& crop : crops) crop.glyph->image = image;
}
void fields(const ScriptTag& tag, std::initializer_list<std::string_view> supported) {
    for (const auto& field : tag.parameters)
        if (std::find(supported.begin(), supported.end(), field.first) == supported.end()
            && !event_routing_field(tag, field.first))
            { if (!command_log_and_return) throw std::invalid_argument("unsupported " + tag.name + " field: " + field.first); }
}
const std::string& required(const ScriptTag& tag, const char* field) {
    const auto value = tag.parameters.find(field);
    if (value == tag.parameters.end())
        throw std::invalid_argument(tag.name + " requires explicit " + field);
    return value->second;
}
bool exact_zero(std::string_view value) { return value == "0"; }
void no_nul(std::string_view value, const char* purpose) {
    if (value.find('\0') != value.npos)
        throw std::invalid_argument(std::string(purpose) + " embedded NUL is unsupported");
}
std::int32_t signed_name(std::string_view name) {
    if (name.empty() || name.size() > 11) throw std::invalid_argument("lyc requires a signed decimal ID");
    std::int32_t value = 0;
    const auto parsed = std::from_chars(name.data(), name.data() + name.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != name.data() + name.size()
        || std::to_string(value) != name)
        throw std::invalid_argument("lyc requires a canonical signed-int root ID");
    return value;
}
unsigned dimension(std::string_view text, const ImageLimits& limits) {
    if (command_log_and_return) {
        const auto value = command_atoi(text);
        if (value <= 0 || static_cast<unsigned>(value) > limits.max_dimension)
            throw std::invalid_argument("lyc dimension exceeds project bounds");
        return static_cast<unsigned>(value);
    }
    if (text.empty()) throw std::invalid_argument("lyc requires positive dimensions");
    for (const auto byte : text)
        if (byte < '0' || byte > '9') throw std::invalid_argument("lyc dimensions require decimal digits");
    unsigned value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || !value
        || value > limits.max_dimension)
        throw std::invalid_argument("lyc dimension exceeds project bounds");
    return value;
}
std::array<std::uint8_t, 4> surface_color(std::string_view text) {
    const bool prefixed = (text.size() == 8 || text.size() == 10) && text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
    if (prefixed) text.remove_prefix(2);
    const bool opaque = text.size() == 6;
    if (text.size() != 6 && text.size() != 8)
        throw std::invalid_argument("lyc color requires RRGGBB or AARRGGBB, optionally prefixed by 0x");
    std::uint32_t value = 0;
    for (const auto c : text) {
        unsigned digit;
        if (c >= '0' && c <= '9') digit = unsigned(c - '0');
        else if (c >= 'a' && c <= 'f') digit = unsigned(c - 'a') + 10;
        else if (c >= 'A' && c <= 'F') digit = unsigned(c - 'A') + 10;
        else throw std::invalid_argument("lyc color contains a nonhexadecimal digit");
        value = value * 16 + digit;
    }
    return {std::uint8_t((value >> 16) & 255), std::uint8_t((value >> 8) & 255),
            std::uint8_t(value & 255), opaque ? std::uint8_t(255) : std::uint8_t(value >> 24)};
}
} // namespace

struct TextLayersCheckpoint::Data {
    OwnedTextCheckpoint text;
    std::shared_ptr<const SelectionState> selection;
};
struct TextLayersRollback::Data {
    std::optional<OwnedTextRollback> text;
    bool text_restored = false;
    std::shared_ptr<const SelectionState> state;
    std::shared_ptr<const unsigned char> owner;
};
struct TextWaitIconEdit::Data {
    std::shared_ptr<const SelectionState> next;
    OwnedTextReadyEdit ready;
};
TextLayersRollback::TextLayersRollback() = default;
TextLayersRollback::~TextLayersRollback() = default;
TextLayersRollback::TextLayersRollback(TextLayersRollback&&) noexcept = default;
TextLayersRollback& TextLayersRollback::operator=(TextLayersRollback&&) noexcept = default;
struct TextLayers::Impl {
    TextLayoutProvider provider;
    TextLayersLimits limits;
    OwnedTextTimeline text;
    TextFontResolver font_resolver;
    TextFontSelector font_selector;
    TextPageGeometry geometry;
    FontStyle fresh_font;
    std::shared_ptr<const SelectionState> state = std::make_shared<SelectionState>();
    struct PreviewReceipt {
        std::weak_ptr<const SelectionState> selection;
        std::optional<std::string> name;
        TextOwnerId owner=0;
        std::uint64_t layout_revision=0,glyph_revision=0;
        bool fixed_children=false;
        std::weak_ptr<const ObservedTextPage> ready_page;
        std::weak_ptr<const void> message;
        std::weak_ptr<const SceneLogicalEnvelope> output;
        std::vector<OwnedTextTimeline::ChildGeometry> children;
    };
    // Direct-mapped, weak receipts retain no glyphs, font faces, or page images.
    // Bound the optional child geometry independently of the text budget.
    std::array<PreviewReceipt,64> previews;
    std::weak_ptr<const SelectionState> ready_selection;
    std::weak_ptr<const void> ready_message;

    std::shared_ptr<const unsigned char> owner = std::make_shared<const unsigned char>(0);
    bool busy = false;
    std::weak_ptr<TextWaitIconEdit::Data> pending_wait_icon;
    TextLinkId next_link = 1; // High-water mark survives rollback/checkpoint restoration.
    std::shared_ptr<SelectionState> copy_selection() const {
        auto next = std::make_shared<SelectionState>(*state);
        prune_retired_layouts(*next, text);
        return next;
    }
    Impl(TextLayoutProvider input, TextLayersLimits bounds, TextFontResolver fonts, TextPageGeometry area,
         TextFontSelector select_font, std::shared_ptr<LayerPropertyOwners> properties, FontStyle fresh)
        : provider(std::move(input)), limits(bounds), text(bounds.owned, std::move(properties)), font_resolver(std::move(fonts)),
          font_selector(std::move(select_font)), geometry(area), fresh_font(std::move(fresh)) {
        if (!limits.max_stack || limits.max_stack > 256 || !limits.max_stack_bytes
            || limits.max_stack_bytes > 64 * 1024)
            throw std::invalid_argument("text message stack limits exceed project bounds");
        if ((provider && (font_resolver || font_selector)) || (font_resolver && font_selector))
            throw std::invalid_argument("choose exactly one prepared, explicit or resource font layout");
        auto initial = std::make_shared<SelectionState>(fresh_font);
        initial->ensure_font_message(""); initial->pages.emplace("", ContinuousTextPage{});
        initial->layered.edit().emplace("", false);
        state = std::move(initial);
    }
    void bind_retirements(SelectionState& next, const std::vector<TextRetiredPage>& rows,
                          std::string_view name, const SelectionState& before) {
        for (const auto& row : rows) {
            if (row.source != text.message_owner(name))
                throw std::logic_error("retirement layout source differs from the real current Text receiver");
            if (row.phase == TextPagePhase::current) {
                next.retained_layouts.emplace(row.owner,
                    RetainedTextLayout{before.pages.at(std::string(name)), before.fonts().current(name)});
                const auto wait = before.wait_icons.find(row.source);
                if (wait != before.wait_icons.end()) next.wait_icons.emplace(row.owner, wait->second);
            } else {
                const auto outgoing = before.outgoing_layouts.find(row.source);
                if (outgoing == before.outgoing_layouts.end())
                    throw std::logic_error("actual outgoing retirement lacks its owning layout/font");
                next.retained_layouts.emplace(row.owner,
                    RetainedTextLayout{ContinuousTextPage{}, outgoing->second.font});
                next.outgoing_layouts.emplace(row.owner, outgoing->second);
            }
        }
        wait_budget(next, limits);
    }
    TextCommandEffects change(const ScriptTag& tag, TextLayersRollback::Data* joined) {
        fields(tag, {"id", "stack", "layered"});
        const auto& name = required(tag, "id");
        no_nul(name, "message ID");
        if (name.size() > limits.owned.max_name_bytes)
            throw std::length_error("text message name budget exceeded");
        const auto layered = tag.parameters.find("layered");
        const int mode = layered == tag.parameters.end() ? 0 : exact_zero(layered->second) ? -1 : 1;
        const auto selected_name = text.selected_message();
        auto next = copy_selection();
        (void)detach_wait(*next, text.message_owner(selected_name));
        next->ensure_font_message(name);
        const bool created = !next->pages.count(name);
        if (created) next->pages.emplace(name);
        const auto existing = next->layered.read().find(name);
        const bool known = existing != next->layered.read().end();
        const bool is_layered = known && existing->second;
        if (!known) next->layered.edit().emplace(name, false);
        if (mode > 0 || (mode < 0 && is_layered)) (void)LayerPath::parse(name);
        const auto stack = tag.parameters.find("stack");
        if (stack == tag.parameters.end() || !exact_zero(stack->second)) {
            if (next->stack.size() >= limits.max_stack)
                throw std::length_error("text message stack count exceeded");
            std::size_t bytes = selected_name.size();
            for (const auto& entry : next->stack) bytes += entry.size();
            if (bytes > limits.max_stack_bytes)
                throw std::length_error("text message stack bytes exceeded");
            next->stack.emplace_back(selected_name);
        }
        TextCommandEffects effects;
        effects.current_message_layer = name;
        if (mode < 0) effects.clear_recorded_commands = name;
        effects.glyph_off = true;
        if (!created && mode == 0) {
            // The only owned-text mutation here already validates and
            // publishes one complete candidate. Compound create/clone
            // paths restore their entry state if any part fails.
            text.select_message(name);
            state = std::move(next);
            return effects;
        }
        // Runtime has already captured this exact text state before any
        // selection/clone operation. Standalone callers take an owned undo.
        OwnedTextRollback standalone;
        if (joined && !joined->text) throw std::logic_error("message conversion requires an owned text rollback");
        if (!joined) standalone = text.stage_rollback();
        auto& undo = joined ? *joined->text : standalone;
        try {
            if (created) text.create_message(name);
            const auto previous = text.message_owner(name);
            bool selected_with_clone = false;
            if (is_layered && mode != 0) {
                if (next->wait_icons.count(previous))
                    throw std::logic_error("cloning a text owner with a wait attachment is unsupported");
                for (auto it = next->retained_layouts.begin(); it != next->retained_layouts.end();) {
                    if (!text.contains_owner(it->first)) it = next->retained_layouts.erase(it);
                    else ++it;
                }
                next->retained_layouts.emplace(previous,
                    RetainedTextLayout{next->pages.at(name), next->fonts().current(name)});
                // New retained-layout admission must precede all effectful
                // child/callback target copying. The actual clone owns its
                // typed child wrappers and has the same planned value graph.
                const auto links = next->links.find(previous);
                // Link callback copies can observe the old selection. With
                // no link cohort, the following select is part of the clone.
                selected_with_clone = links == next->links.end();
                text.clone_message_with_layout(name, [&](std::size_t planned_payload) {
                    return outgoing_budget(*next, planned_payload, limits);
                }, selected_with_clone ? OwnedTextTimeline::ClonedRootSelection::select
                                       : OwnedTextTimeline::ClonedRootSelection::keep);
                if (links != next->links.end()) {
                    auto clone = links->second;
                    clone.collecting.reset();
                    for (auto& link : clone.links) {
                        if (next_link == UINT64_MAX) throw std::overflow_error("text link identity space exhausted");
                        link.info.id = next_link++;
                        if (link.callbacks) link.callbacks = std::make_shared<const TextLinkCallbacks>(link.callbacks->clone());
                    }
                    next->links.insert_or_assign(text.message_owner(name), std::move(clone));
                    next->links.erase(previous);
                    link_budget(*next, limits);
                }
            }
            if (mode > 0 || (mode < 0 && is_layered))
                effects.root = MessageRootChange{name, mode > 0, text.message_owner(name), previous};
            if (mode != 0 && is_layered != (mode > 0))
                next->layered.edit().at(name) = mode > 0;
            if (!selected_with_clone) text.select_message(name);
        } catch (...) {
            if (!text.rollback(std::move(undo))) std::terminate();
            if (joined) joined->text_restored = true;
            throw;
        }
        state = std::move(next);
        return effects;
    }
    TextCommandEffects close(const ScriptTag& tag) {
        fields(tag, {});
        TextCommandEffects effects;
        if (state->stack.empty()) return effects;
        auto next = copy_selection();
        (void)detach_wait(*next, text.message_owner(text.selected_message()));
        effects.current_message_layer = next->stack.back();
        effects.glyph_off = true;
        text.select_message(next->stack.back());
        next->stack.pop_back();
        state = std::move(next);
        return effects;
    }
    TextCommandEffects print(const ScriptTag& tag, TextCommandOptions options) {
        fields(tag, {"data", "com", "function"});
        if (state->empty_providers.count(text.selected_message()))
            throw std::logic_error("default cloned Text owner has no font/layout providers");
        const auto field = tag.parameters.find("data");
        const std::string_view data = field == tag.parameters.end() ? std::string_view{} : field->second;
        no_nul(data, "print data");
        if (state->ruby) {
            auto next = copy_selection();
            if (data.size() > 64 * 1024 - next->ruby->data.size())
                throw std::length_error("ruby main-text collection exceeds 64 KiB");
            next->ruby->data.append(data.data(), data.size());
            TextCommandEffects effects; effects.accepted_bytes = data.size();
            if (options.record_history) effects.history = tag;
            state = std::move(next); return effects;
        }
        const auto message = text.selected_layout();
        TextLayoutResult layout;
        std::shared_ptr<SelectionState> next;
        std::vector<TextGlyphPosition> positions;
        const auto& style = state->fonts().current(message.id);
        // Stateful resource selection implements COneBlock even before a font
        // tag supplies optional layout fields. Starting it as a plain page
        // would lose the block structure needed by later rules/font changes.
        const bool observed = bool(font_selector) || bool(state->pages.at(message.id).observed)
            || observed_font_layout(style);
        if (!data.empty()) {
            const TextLayoutRequest request{message.id, data, message.next_glyph_id, message.block_count};
            if (font_resolver || font_selector) {
                if (observed && !state->pages.at(message.id).observed && message.next_glyph_id)
                    throw std::logic_error("switching an occupied plain page to observed layout is unsupported");
                next = copy_selection();
                const auto links = next->links.find(message.owner_id);
                const auto* link_page = links == next->links.end() ? nullptr : &links->second;
                auto resolve = link_font_resolver(font_resolver, link_page);
                TextFontBlockSelector select_block;
                if (font_selector)
                    select_block = staged_font_blocks(font_selector, next->backends.edit()[message.id], link_page);
                auto prepared = observed
                    ? prepare_observed_text(request, style, geometry, state->pages.at(message.id), resolve, select_block)
                    : prepare_continuous_text(request, style, geometry, state->pages.at(message.id), resolve);
                layout = std::move(prepared.text); positions = std::move(prepared.positions);
                next->pages.edit_page(message.id) = std::move(prepared.next);
                pack_glyphs(layout.block, observed);
                // Choosing the block state model must not remove the existing
                // embedding geometry clip before font layout fields are set.
                if (!observed || (font_selector && !observed_font_layout(style))) {
                    const auto left = int(std::floor(geometry.origin.x)), top = int(std::floor(geometry.origin.y));
                    layout.block.page_clip = PixelRect{left, top,
                        int(std::ceil(geometry.origin.x + geometry.width)) - left,
                        int(std::ceil(geometry.origin.y + geometry.height)) - top};
                }
            } else {
                if (observed) throw std::logic_error("observed text requires an actual font resolver");
                if (!provider) throw std::logic_error("nonempty print requires a real glyph/layout provider");
                layout = provider(request);
            }
        }
        switch (layout.disposition) {
        case TextPushDisposition::accepted:
            if (layout.accepted_bytes != data.size())
                throw std::invalid_argument("accepted layout did not consume all input bytes");
            break;
        case TextPushDisposition::overflow:
            if (layout.accepted_bytes >= data.size())
                throw std::invalid_argument("overflow requires an actual remainder");
            break;
        case TextPushDisposition::cannot_fit:
            if (layout.accepted_bytes || !layout.block.glyphs.empty() || layout.block.missing_font)
                throw std::invalid_argument("cannot-fit layout must not publish glyphs");
            break;
        default: throw std::invalid_argument("unknown text push disposition");
        }
        if (layout.accepted_bytes > data.size()
            || (!layout.accepted_bytes && (!layout.block.glyphs.empty() || layout.block.missing_font))
            || (layout.accepted_bytes && layout.block.glyphs.empty()
                && !layout.block.missing_font
                && !only_linefeeds(data.substr(0, layout.accepted_bytes))))
            throw std::invalid_argument("accepted text bytes and real glyph payload disagree");
        TextCommandEffects effects;
        effects.disposition = layout.disposition;
        effects.accepted_bytes = layout.accepted_bytes;
        if (layout.disposition == TextPushDisposition::cannot_fit) return effects;
        if (options.record_history) {
            effects.history = tag;
            if (layout.disposition == TextPushDisposition::overflow)
                effects.history->parameters["data"] = std::string(data.substr(0, layout.accepted_bytes));
        }
        if (layout.disposition == TextPushDisposition::overflow) {
            effects.overflowed = true;
            if (options.queue_overflow && !style.overflow) {
                ScriptTag remainder = tag;
                remainder.parameters["data"] = std::string(data.substr(layout.accepted_bytes));
                effects.append.push_back({"@", {}, {}, -1});
                effects.append.push_back({"rp", {}, {}, -1});
                effects.append.push_back(std::move(remainder));
                for (const auto& command : effects.append) (void)validate_tag(command);
            }
        }
        std::optional<OwnedTextRollback> payload_undo;
        if ((!state->outgoing_layouts.empty() || !state->retained_layouts.empty()) && layout.accepted_bytes)
            payload_undo.emplace(text.stage_rollback());
        try {
        if (next && layout.accepted_bytes)
            append_link_characters(*next, message.owner_id, message.next_glyph_id, layout.block.glyphs.size(), limits);
        if (!layout.block.glyphs.empty() || layout.block.missing_font || (layout.accepted_bytes && !positions.empty()))
            text.append_prepared_block(layout.block, positions);
        else if (next && layout.accepted_bytes && next->pages.at(message.id).observed
                 && !next->pages.at(message.id).observed->ready) {
            // LF-only print changes the same logical page as rt but has no new
            // character payload. Invalidate the actual owner without creating
            // a fake batch, consuming IDs or finishing its captured handles.
            auto ready = text.stage_prepare_owner(message.owner_id, {}, TextReadyPolicy::invalidate);
            if (!text.can_commit_prepare_owner(ready) || !text.commit_prepare_owner(std::move(ready)))
                std::terminate();
        }
        if (payload_undo) outgoing_budget(next ? *next : *state, text.stats().payload_bytes, limits);
        if (next && layout.accepted_bytes) state = std::move(next);
        } catch (...) {
            if (payload_undo && !text.rollback(std::move(*payload_undo))) std::terminate();
            throw;
        }
        return effects;
    }
    TextCommandEffects link(const ScriptTag& tag, TextCommandOptions options) {
        TextCommandEffects effects;
        const auto owner = text.message_owner(text.selected_message());
        auto next = copy_selection();
        if (tag.name == "link") {
            fields(tag, {"type", "color", "shadowcolor", "outlinecolor", "handler", "file", "label", "call"});
            if (!font_resolver && !font_selector) throw std::logic_error("link text requires an actual font resolver");
            const auto type = tag.parameters.find("type");
            if (type != tag.parameters.end() && type->second != "0" && type->second != "1")
                throw std::invalid_argument("link type requires the evidenced ordinary 0 or 1");
            auto& logical = next->pages.edit_page(std::string(text.selected_message()));
            if (!logical.observed) {
                if (text.owner_text_count(owner) || !empty_plain_page(logical))
                    throw std::logic_error("link cannot migrate an occupied plain page");
                logical.observed = std::make_shared<const ObservedTextPage>();
            }
            auto& page = next->links[owner];
            if (page.links.size() == 256) throw std::length_error("link count exceeds 256 per owner");
            if (next_link == UINT64_MAX) throw std::overflow_error("text link identity space exhausted");
            LinkState link;
            link.info.id = next_link; link.info.event = tag;
            link.square = type == tag.parameters.end() || type->second == "0";
            link.info.square = link.square;
            if (!link.square) link.colors = {link_color(tag, "color"), link_color(tag, "shadowcolor"), link_color(tag, "outlinecolor")};
            page.links.push_back(std::move(link)); page.collecting = page.links.size() - 1;
            link_budget(*next, limits);
            if (options.record_history) effects.history = tag;
            state = std::move(next); ++next_link; return effects;
        }
        fields(tag, {});
        const auto page = next->links.find(owner);
        if (tag.name == "/link") {
            if (page != next->links.end()) page->second.collecting.reset();
            if (options.record_history) effects.history = tag;
            state = std::move(next); return effects;
        }
        if (page == next->links.end()) return effects;
        const bool enabled = builtin_command_route(tag.name) == "linkenable";
        auto undo = text.stage_rollback();
        try {
            for (auto& link : page->second.links) {
                link.info.enabled = enabled;
                if (!enabled && link.square) {
                    text.change_square_emphasis(owner, link.info.characters, TextSquareEmphasis::cancel);
                }
            }
            state = std::move(next); return effects;
        } catch (...) {
            if (!text.rollback(std::move(undo))) std::terminate();
            throw;
        }
    }
    TextCommandEffects ruby(const ScriptTag& tag, TextCommandOptions options) {
        TextCommandEffects effects;
        if (tag.name == "ruby") {
            fields(tag, {"text"});
            if (state->ruby) throw std::logic_error("nested ruby collection is unsupported");
            const auto annotation = tag.parameters.find("text");
            auto next = copy_selection();
            RubyCollection collected;
            if (annotation != tag.parameters.end()) collected.annotation = annotation->second;
            no_nul(collected.annotation, "ruby annotation");
            if (collected.annotation.size() > 64 * 1024)
                throw std::length_error("ruby annotation exceeds 64 KiB");
            next->ruby = std::move(collected);
            if (options.record_history) effects.history = tag;
            state = std::move(next); return effects;
        }
        fields(tag, {});
        if (!state->ruby) throw std::logic_error("ruby close requires an open collection");
        auto next = copy_selection();
        const auto selected_message = text.selected_layout();
        const auto& style = next->fonts().current(selected_message.id);
        const auto& page = next->pages.at(selected_message.id);
        if (!page.observed && selected_message.next_glyph_id)
            throw std::logic_error("ruby cannot migrate an occupied plain page");
        if (!font_resolver && !font_selector)
            throw std::logic_error("ruby requires an actual font resolver or selector");
        // A selector may borrow its candidate for the synchronous resolver.
        // Declare this owner first so both wrapped resolvers die before it.
        FontBackendSelection main_backend, annotation_backend;
        TextFontResolver main_resolver = font_resolver, ruby_resolver = font_resolver;
        const auto links = next->links.find(selected_message.owner_id);
        const auto* link_page = links == next->links.end() ? nullptr : &links->second;
        main_resolver = link_font_resolver(std::move(main_resolver), link_page);
        ruby_resolver = link_font_resolver(std::move(ruby_resolver), link_page, true);
        TextFontBlockSelector select_main, select_ruby;
        if (font_selector) {
            const auto old_backend = next->backends.read().find(selected_message.id);
            if (old_backend != next->backends.read().end()) main_backend = old_backend->second;
            select_main = [&](const FontStyle& font) {
                auto result = font_selector(font, main_backend);
                result.resolve = link_font_resolver(std::move(result.resolve), link_page);
                return result;
            };
            select_ruby = [&](const FontStyle& font) {
                // Preserve the existing independent annotation selection. Both
                // candidates stay local until the indivisible block fits.
                annotation_backend = main_backend;
                auto result = font_selector(font, annotation_backend);
                result.resolve = link_font_resolver(std::move(result.resolve), link_page, true);
                return result;
            };
        }
        auto prepared = prepare_observed_ruby({selected_message.id, next->ruby->data,
            selected_message.next_glyph_id, selected_message.block_count}, next->ruby->annotation,
            style, geometry, page, main_resolver, ruby_resolver, select_main, select_ruby);
        effects.disposition = prepared.text.disposition;
        effects.accepted_bytes = prepared.text.accepted_bytes;
        if (prepared.text.disposition == TextPushDisposition::overflow) {
            effects.overflowed = true;
            if (options.queue_overflow && !style.overflow) effects.append = {{"@", {}, {}, -1}, {"rp", {}, {}, -1}, tag};
            else next->ruby.reset();
            state = std::move(next); return effects;
        }
        next->ruby.reset();
        if (prepared.text.disposition == TextPushDisposition::cannot_fit) {
            state = std::move(next); return effects;
        }
        if (font_selector && prepared.text.accepted_bytes) next->backends.edit()[selected_message.id] = std::move(main_backend);
        if (options.record_history) effects.history = tag;
        pack_glyphs(prepared.text.block, true);
        append_link_characters(*next, selected_message.owner_id, selected_message.next_glyph_id,
            prepared.text.block.glyphs.size(), limits);
        next->pages.edit_page(selected_message.id) = std::move(prepared.next);
        auto undo = text.stage_rollback();
        try {
            if (!prepared.text.block.glyphs.empty() || prepared.text.block.missing_font)
                text.append_prepared_block(prepared.text.block, prepared.positions);
            else if (prepared.text.accepted_bytes) {
                auto edit = text.stage_prepare_owner(selected_message.owner_id, {}, TextReadyPolicy::invalidate);
                if (!text.can_commit_prepare_owner(edit) || !text.commit_prepare_owner(std::move(edit))) std::terminate();
            }
            if (!next->outgoing_layouts.empty() || !next->retained_layouts.empty())
                outgoing_budget(*next, text.stats().payload_bytes, limits);
            state = std::move(next); return effects;
        } catch (...) {
            if (!text.rollback(std::move(undo))) std::terminate();
            throw;
        }
    }
    TextCommandEffects font(const ScriptTag& tag, TextCommandOptions options) {
        const auto message = text.selected_message();
        auto next = copy_selection();
        next->edit_fonts().apply(tag, message);
        TextCommandEffects effects;
        if (options.record_history && tag.name != "fontdefault") effects.history = tag;
        state = std::move(next);
        return effects;
    }
    TextCommandEffects linefeed(const ScriptTag& tag, TextCommandOptions options) {
        fields(tag, {"omitblankline"});
        const auto name = text.selected_message();
        auto next = copy_selection();
        auto& page = next->pages.edit_page(std::string(name));
        // Occupied legacy/provider pages have no evidenced block roles. Do
        // not reconstruct omit semantics from glyph count or pixel bounds.
        if (!page.observed) {
            if (text.owner_text_count(text.message_owner(name)) || !empty_plain_page(page))
                throw std::logic_error("rt requires the actual observed block layout on an occupied page");
        }
        auto observed = page.observed ? std::make_shared<ObservedTextPage>(*page.observed)
                                     : std::make_shared<ObservedTextPage>();
        const auto omit = tag.parameters.find("omitblankline");
        const bool was_automatic = observed->lines.back().automatic;
        const bool created = linefeed_observed_text(*observed, next->fonts().current(name), geometry,
            omit != tag.parameters.end() && !exact_zero(omit->second));
        if (created || was_automatic) {
            if (page.generation == std::numeric_limits<std::uint64_t>::max())
                throw std::overflow_error("text layout generation exhausted");
            ++page.generation;
        }
        page.observed = std::move(observed);
        TextCommandEffects effects;
        if (options.record_history) effects.history = tag;
        if (created) {
            auto ready = text.stage_prepare_owner(text.message_owner(name), {}, TextReadyPolicy::invalidate);
            if (!text.can_commit_prepare_owner(ready) || !text.commit_prepare_owner(std::move(ready)))
                std::terminate();
        }
        state = std::move(next);
        return effects;
    }
    TextCommandEffects rules(const ScriptTag& tag, TextCommandOptions options) {
        const auto name = text.selected_message();
        auto next = copy_selection();
        auto& page = next->pages.edit_page(std::string(name));
        if (!page.observed && text.owner_text_count(text.message_owner(name)))
            throw std::logic_error("configuring observed rules on an occupied plain page is unsupported");
        auto observed = page.observed ? std::make_shared<ObservedTextPage>(*page.observed)
                                      : std::make_shared<ObservedTextPage>();
        configure_observed_text(*observed, tag);
        page.observed = std::move(observed);
        TextCommandEffects effects;
        if (options.record_history) effects.history = tag;
        state = std::move(next);
        return effects;
    }
    void ready_owner(TextOwnerId owner_id, ContinuousTextPage& page, const FontStyle& font,
                     bool invalidate = false, SelectionState* budget_state = nullptr) {
        std::vector<TextGlyphPosition> positions;
        if (page.observed) {
            auto observed = page.observed;
            const bool prepared = text.owner_prepared(owner_id);
            if (invalidate || !prepared || !observed->ready ||
                std::any_of(observed->lines.begin(), observed->lines.end(),
                            [](const auto& line) { return !line.ready_origin_known; })) {
                auto updated = std::make_shared<ObservedTextPage>(*observed);
                updated->ready = false;
                positions = ready_observed_text(*updated, font, geometry);
                observed = std::move(updated);
            }
            const auto policy = prepared && !invalidate
                ? TextReadyPolicy::geometry_only : TextReadyPolicy::ordinary_observed;
            auto ready = text.stage_prepare_owner(owner_id, positions, policy, actual_block_layouts(*observed));
            page.observed = std::move(observed);
            if (budget_state) outgoing_budget(*budget_state, ready.candidate_payload_bytes(), limits);
            if (!text.can_commit_prepare_owner(ready) || !text.commit_prepare_owner(std::move(ready)))
                std::terminate();
        } else {
            if (budget_state) outgoing_budget(*budget_state, text.stats().payload_bytes, limits);
            text.prepare_owner(owner_id, {}, invalidate);
        }
    }
    void ready(SelectionState& next, bool invalidate = false) {
        const auto name = text.selected_message();
        const auto owner = text.message_owner(name);
        ready_owner(owner, next.pages.edit_page(std::string(name)), next.fonts().current(name), invalidate, &next);
        const auto link = next.links.find(owner);
        if (link != next.links.end()) link->second.collecting.reset();
    }
    TextAssignResult transition_alpha(bool restore) {
        const auto index = static_cast<std::size_t>(restore ? TextTweenConfiguration::show : TextTweenConfiguration::hide);
        const auto found = state->tweens.read().find(text.selected_message());
        const auto specs = found == state->tweens.read().end() ? std::vector<TextAlphaTween>{} : found->second[index];
        auto next = copy_selection();
        auto undo = text.stage_rollback();
        try {
            std::vector<TextRetiredPage> retired;
            text.cancel_tweens(&retired);
            bind_retirements(*next, retired, text.selected_message(), *state);
            ready(*next, true);
            text.prepare_observed_alpha();
            auto result = text.assign_tweens(specs, false);
            if (!next->outgoing_layouts.empty() || !next->retained_layouts.empty())
                outgoing_budget(*next, text.stats().payload_bytes, limits);
            state = std::move(next);
            return result;
        } catch (...) {
            if (!text.rollback(std::move(undo))) std::terminate();
            throw;
        }
    }
    TextCommandEffects scetween(const ScriptTag& tag, TextCommandOptions options) {
        fields(tag, {"mode", "type", "param", "ease", "diff", "time", "msec", "delay", "randomdelay", "repeat", "block"});
        const auto& kind = required(tag, "type");
        const auto index = kind == "in" ? 0u : kind == "out" ? 1u : kind == "show" ? 2u : kind == "hide" ? 3u : 4u;
        if (index == 4) throw std::invalid_argument("unsupported scetween type");
        const auto& mode = required(tag, "mode");
        if (mode != "init" && mode != "add") throw std::invalid_argument("unsupported scetween mode");
        if (mode == "init") fields(tag, {"mode", "type"});
        TextAlphaTween spec;
        if (mode == "add") {
            const auto& parameter = required(tag, "param");
            if (parameter == "alpha") spec.property = TextTweenProperty::alpha;
            else if (parameter == "left") spec.property = TextTweenProperty::left;
            else if (parameter == "top") spec.property = TextTweenProperty::top;
            else if (parameter == "xscale") spec.property = TextTweenProperty::scale_x;
            else if (parameter == "yscale") spec.property = TextTweenProperty::scale_y;
            else if (parameter == "rotate") spec.property = TextTweenProperty::rotate;
            else throw std::invalid_argument("scetween parameter lacks a supported character consumer");
            spec.ease = parse_text_tween_ease(required(tag, "ease"));
            const auto& diff = required(tag, "diff");
            double difference = 0;
            const auto converted = parse_decimal_chars(diff.data(), diff.data() + diff.size(), difference);
            if (diff.empty() || converted.ec != std::errc{} || converted.ptr != diff.data() + diff.size()
                || !std::isfinite(difference) || std::abs(difference) > 1000000)
                throw std::invalid_argument("scetween difference exceeds finite project bounds");
            float normalized = static_cast<float>(difference);
            if (spec.property == TextTweenProperty::alpha) normalized /= 255.0f;
            else if (spec.property == TextTweenProperty::scale_x || spec.property == TextTweenProperty::scale_y)
                normalized /= 100.0f;
            spec.delta = normalized;
            auto time = tag.parameters.find("time");
            if (time == tag.parameters.end()) time = tag.parameters.find("msec");
            unsigned duration = 0;
            if (time != tag.parameters.end()) {
                const auto& value = time->second;
                const auto parsed = std::from_chars(value.data(), value.data() + value.size(), duration);
                if (value.empty() || parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size()
                    || duration > unsigned(INT32_MAX))
                    throw std::invalid_argument("scetween duration requires nonnegative int32 decimal");
            }
            if (const auto delay = tag.parameters.find("delay"); delay != tag.parameters.end()) {
                unsigned value = 0;
                const auto& source = delay->second;
                const auto parsed = parse_decimal_chars(source.data(), source.data() + source.size(), value);
                if (source.empty() || parsed.ec != std::errc{} || parsed.ptr != source.data() + source.size()
                    || value > unsigned(INT32_MAX))
                    throw std::invalid_argument("scetween delay requires nonnegative int32 decimal");
                spec.glyph_delay = value;
            }
            const auto flag = [&](const char* key) {
                const auto field = tag.parameters.find(key);
                if (field == tag.parameters.end()) return false;
                if (field->second != "0" && field->second != "1")
                    throw std::invalid_argument("scetween boolean field requires 0 or 1");
                return field->second == "1";
            };
            spec.random_delay = flag("randomdelay"); spec.entire_block = flag("block");
            if (const auto repeat = tag.parameters.find("repeat"); repeat != tag.parameters.end()) {
                const auto& value = repeat->second; std::int32_t count = 0;
                const auto parsed = std::from_chars(value.data(), value.data() + value.size(), count);
                if (value.empty() || parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || count < -1)
                    throw std::invalid_argument("scetween repeat requires int32 >= -1");
                spec.yoyo = count;
            }
            spec.duration = duration;
            spec.direction = index == 1 || index == 3 ? TextAlphaDirection::to_offset : TextAlphaDirection::from_offset;
            spec.observed_float_alpha = true;
        }
        auto next = copy_selection();
        const auto name = std::string(text.selected_message());
        auto& vector = next->tweens.edit()[name][index];
        next->tween_presence.edit()[name][index] = true;
        if (mode == "init") vector.clear();
        else {
            if (vector.size() >= 8) throw std::length_error("scetween configuration budget exceeded");
            vector.push_back(spec);
        }
        TextCommandEffects effects;
        if (options.record_history) effects.history = tag;
        state = std::move(next);
        return effects;
    }
};

TextLayers::TextLayers(TextLayoutProvider provider, TextLayersLimits limits, TextFontResolver fonts,
                       TextPageGeometry geometry, TextFontSelector select_font,
                       std::shared_ptr<LayerPropertyOwners> properties, FontStyle fresh_font)
    : impl_(std::make_unique<Impl>(std::move(provider), limits, std::move(fonts), geometry,
                                 std::move(select_font), std::move(properties), std::move(fresh_font))) {}
TextLayers::~TextLayers() = default;
TextMessageIdentity TextLayers::ensure_message(std::string_view name) {
    Guard guard(impl_->busy, impl_->text.has_staged_update());
    no_nul(name, "message ID");
    if (name.size() > impl_->limits.owned.max_name_bytes)
        throw std::length_error("text message name budget exceeded");
    const auto found = impl_->state->pages.find(name);
    if (found != impl_->state->pages.end())
        return {std::string(name), impl_->text.message_owner(name), impl_->state->layered.read().at(std::string(name))};
    auto next = impl_->copy_selection();
    next->ensure_font_message(name); next->pages.emplace(std::string(name), ContinuousTextPage{});
    next->layered.edit().emplace(std::string(name), false);
    TextMessageIdentity result{std::string(name), 0, false};
    impl_->text.create_message(name);
    result.owner = impl_->text.message_owner(name);
    impl_->state = std::move(next);
    return result;
}
TextMessageIdentity TextLayers::clone_message(std::string_view source, std::string_view destination, bool copy) {
    Guard guard(impl_->busy, impl_->text.has_staged_update());
    if (impl_->state->ruby) throw std::logic_error("Text cloning during an open ruby collector is unsupported");
    const auto original = impl_->text.message_owner(source);
    if (impl_->state->pages.count(destination)) throw std::invalid_argument("Text clone destination already exists");
    const auto links = impl_->state->links.find(original);
    if (links != impl_->state->links.end() && links->second.collecting)
        throw std::logic_error("Text cloning during an open Link collector is unsupported");
    auto next = impl_->copy_selection();
    next->edit_fonts().clone_message(source, destination, copy);
    next->pages.emplace(std::string(destination), copy ? next->pages.at(std::string(source)) : ContinuousTextPage{});
    const bool layered = copy && next->layered.read().at(std::string(source));
    next->layered.edit().emplace(std::string(destination), layered);
    if (copy) {
        const auto tween = next->tweens.read().find(source);
        if (tween != next->tweens.read().end()) next->tweens.edit().emplace(std::string(destination), tween->second);
        const auto presence = next->tween_presence.read().find(source);
        if (presence != next->tween_presence.read().end()) next->tween_presence.edit().emplace(std::string(destination), presence->second);
        const auto backend = next->backends.read().find(source);
        if (backend != next->backends.read().end()) next->backends.edit().emplace(std::string(destination), backend->second);
    }
    const auto outgoing = next->outgoing_layouts.find(original);
    if (copy && outgoing != next->outgoing_layouts.end() && outgoing->second.wait_icon)
        throw std::logic_error("Text Clone with an outgoing wait attachment is unsupported");
    if (!copy || next->empty_providers.count(source)) next->empty_providers.emplace(destination);
    // All actual current/outgoing layout copies exist before any callback or
    // child clone target runs. Admit their combined retained metadata now.
    if (copy && outgoing != next->outgoing_layouts.end())
        next->outgoing_layouts.emplace(0, outgoing->second);
    std::optional<WaitIconBinding> wait;
    if (copy) {
        const auto original_wait = next->wait_icons.find(original);
        if (original_wait != next->wait_icons.end()) {
            if (!original_wait->second.link.holder->clone)
                throw std::logic_error("Text Clone needs the actual wait-holder clone capability");
            wait = original_wait->second;
            if (wait->first_character) {
                const auto blocks = impl_->text.owner_current_blocks(original);
                const auto first = *wait->first_character;
                if (std::none_of(blocks.begin(), blocks.end(), [first](const auto& block) {
                    return std::any_of(block.glyphs.begin(), block.glyphs.end(), [first](const auto& glyph) { return glyph.id == first; });
                })) throw std::logic_error("Text wait attachment lacks its actual owning glyph block");
            }
        }
    }
    if (wait) { next->wait_icons.emplace(0, *wait); wait_budget(*next, impl_->limits); }
    TextCloneAdmission admission;
    admission.reserved_layout_payload_bytes = outgoing_budget(*next,
        impl_->text.clone_message_payload_bytes(source, destination, copy), impl_->limits);
    ActualCloneBlocks blocks;
    const auto& source_page = next->pages.at(std::string(source));
    if (copy) {
        capture_clone_blocks(blocks, source_page, TextPagePhase::current);
        if (outgoing != next->outgoing_layouts.end())
            capture_clone_blocks(blocks, outgoing->second.page, TextPagePhase::outgoing);
    }
    const auto wait_block = wait ? clone_wait_block(source_page, *wait) : 0;
    std::optional<LinkPage> copied_links;
    if (copy && links != impl_->state->links.end()) {
        copied_links = links->second; copied_links->collecting.reset();
        for (auto& link : copied_links->links) {
            if (impl_->next_link == UINT64_MAX) throw std::overflow_error("Text clone Link identity space exhausted");
            link.info.id = impl_->next_link++;
            if (link.callbacks) link.callbacks = std::make_shared<const TextLinkCallbacks>(link.callbacks->clone());
        }
    }
    // Allocate every selection binding before ordinary child copying. The
    // unused owner zero is a private node key, rekeyed without allocation only
    // after the actual timeline has published its new owner.
    TextMessageIdentity identity{std::string(destination), 0, layered};
    if (copied_links) {
        next->links.emplace(0, std::move(*copied_links));
        next->links.erase(original); // Native outer source group/latch transfer.
        link_budget(*next, impl_->limits);
    }
    bool cloned_wait = false;
    const auto attachments = [&](TextPagePhase phase, std::size_t block) {
        if (!wait || phase != TextPagePhase::current || cloned_wait || block != wait_block) return;
        const auto prior = wait->link.holder;
        auto holder = prior->clone();
        if (!holder || holder == prior || holder->root == scene_root || holder->root == prior->root)
            throw std::logic_error("wait-holder clone did not produce an actual independent subtree");
        next->wait_icons.at(0).link.holder = std::move(holder); cloned_wait = true;
    };
    // Earlier Link source transfers survive later target/attachment failure.
    // An attachment failure still cannot leave a published destination with
    // no corresponding selection/layout owner.
    const auto cloned = impl_->text.clone_message_impl(source, destination, copy, blocks, attachments, admission);
    const auto rekey = [cloned](auto& bindings) {
        auto node = bindings.extract(0);
        if (!node.empty()) { node.key() = cloned; bindings.insert(std::move(node)); }
    };
    rekey(next->links); rekey(next->wait_icons); rekey(next->outgoing_layouts);
    impl_->state = std::move(next);
    identity.owner = cloned; return identity;
}
std::shared_ptr<TextLayers> TextLayers::fork_owner(TextOwnerId expected_source) {
    Guard guard(impl_->busy, impl_->text.has_staged_update());
    const auto source_name = impl_->text.owner_name(expected_source);
    if (!source_name) throw std::invalid_argument("Text fork needs its actual live named source receiver");
    const std::string name(*source_name);
    if (impl_->state->ruby || impl_->state->empty_providers.count(name))
        throw std::logic_error("Text fork requires closed collectors and an actual source provider");
    const auto links = impl_->state->links.find(expected_source);
    if (links != impl_->state->links.end() && links->second.collecting)
        throw std::logic_error("Text fork cannot copy an open Link collector");
    auto receiver = std::make_shared<TextLayers>(impl_->provider, impl_->limits, impl_->font_resolver,
        impl_->geometry, impl_->font_selector, impl_->text.property_factory(), impl_->fresh_font);
    auto target = std::make_shared<SelectionState>(impl_->fresh_font); target->stack = {""};
    // Only serial FontStyle values use this typed value adapter. Actual Text
    // pages/children are copied through the common live clone producer below.
    PortableFontState fonts; fonts.defaults = impl_->state->fonts().defaults();
    fonts.messages.emplace("", PortableFontStacks{impl_->state->fonts().stack(name), impl_->state->fonts().page_start(name)});
    target->edit_fonts().import_portable_state(fonts);
    target->pages.emplace("", impl_->state->pages.at(name)); target->layered.edit().emplace("", false);
    const auto tweak = impl_->state->tweens.read().find(name);
    if (tweak != impl_->state->tweens.read().end()) target->tweens.edit().emplace("", tweak->second);
    const auto presence = impl_->state->tween_presence.read().find(name);
    if (presence != impl_->state->tween_presence.read().end()) target->tween_presence.edit().emplace("", presence->second);
    const auto backend = impl_->state->backends.read().find(name);
    if (backend != impl_->state->backends.read().end()) target->backends.edit().emplace("", backend->second);
    auto source_next = impl_->copy_selection();
    const auto outgoing = impl_->state->outgoing_layouts.find(expected_source);
    if (outgoing != impl_->state->outgoing_layouts.end()) {
        if (outgoing->second.wait_icon)
            throw std::logic_error("Text fork outgoing wait holder lacks a proved copy protocol");
        target->outgoing_layouts.emplace(0, outgoing->second);
    }
    std::optional<WaitIconBinding> wait;
    const auto waiting = impl_->state->wait_icons.find(expected_source);
    if (waiting != impl_->state->wait_icons.end()) {
        if (!waiting->second.link.holder->clone)
            throw std::logic_error("Text fork needs the actual wait-holder clone producer");
        wait = waiting->second; target->wait_icons.emplace(0, *wait);
    }
    wait_budget(*target, impl_->limits);
    TextCloneAdmission source_admission, destination_admission;
    source_admission.reserved_layout_payload_bytes = outgoing_budget(*source_next,
        impl_->text.stats().payload_bytes, impl_->limits);
    destination_admission.reserved_layout_payload_bytes = outgoing_budget(*target,
        impl_->text.clone_owner_payload_bytes_to(receiver->impl_->text, expected_source), impl_->limits);
    ActualCloneBlocks blocks;
    const auto& source_page = impl_->state->pages.at(name);
    capture_clone_blocks(blocks, source_page, TextPagePhase::current);
    if (outgoing != impl_->state->outgoing_layouts.end())
        capture_clone_blocks(blocks, outgoing->second.page, TextPagePhase::outgoing);
    const auto wait_block = wait ? clone_wait_block(source_page, *wait) : 0;
    // Layout and wait nodes are reserved before any callback target CopyCtor.
    // Source's outer Link group moves only on complete fork success.
    if (links != impl_->state->links.end()) {
        auto copied = links->second; copied.collecting.reset();
        for (auto& link : copied.links) {
            if (receiver->impl_->next_link == UINT64_MAX) throw std::overflow_error("Text fork Link identity exhausted");
            link.info.id = receiver->impl_->next_link++;
            if (link.callbacks) link.callbacks = std::make_shared<const TextLinkCallbacks>(link.callbacks->clone());
        }
        target->links.emplace(0, std::move(copied)); source_next->links.erase(expected_source);
        link_budget(*target, impl_->limits);
    }
    bool wait_copied = false;
    const auto after_block = [&](TextPagePhase phase, std::size_t block) {
        if (!wait || wait_copied || phase != TextPagePhase::current || block != wait_block) return;
        const auto original = wait->link.holder; auto copied = original->clone();
        if (!copied || copied == original || copied->root == scene_root || copied->root == original->root)
            throw std::logic_error("Text fork wait clone did not produce an independent actual subtree");
        target->wait_icons.at(0).link.holder = std::move(copied); wait_copied = true;
    };
    const auto owner = impl_->text.clone_owner_to(receiver->impl_->text, expected_source, blocks, after_block,
        source_admission, destination_admission);
    const auto rekey = [owner](auto& bindings) {
        auto node = bindings.extract(0); if (!node.empty()) { node.key() = owner; bindings.insert(std::move(node)); }
    };
    rekey(target->links); rekey(target->wait_icons); rekey(target->outgoing_layouts);
    impl_->state = std::move(source_next); receiver->impl_->state = std::move(target);
    return receiver;
}
void TextLayers::swap(TextLayers& other) noexcept {
    if (impl_->busy || other.impl_->busy || impl_->text.has_staged_update()
        || other.impl_->text.has_staged_update()) std::terminate();
    impl_.swap(other.impl_);
}
bool TextLayers::handles(std::string_view command) const noexcept {
    return command == "chgmsg" || command == "/chgmsg" || command == "print" || command == "rt" || command == "scetween"
        || command == "scein" || command == "sceout" || command == "ruby" || command == "/ruby"
        || command == "link" || command == "/link" || builtin_command_route(command) == "linkenable" || command == "linkdisable"
        || command == "indent" || command == "indentmodify" || command == "wordparts" || command == "prohibit"
        || impl_->state->fonts().handles(command);
}
TextCommandEffects TextLayers::apply(const ScriptTag& tag, TextCommandOptions options) {
    return apply_with_rollback(tag, options, nullptr);
}
TextCommandEffects TextLayers::apply_with_rollback(const ScriptTag& tag, TextCommandOptions options,
                                                   TextLayersRollback* rollback) {
    Guard guard(impl_->busy, impl_->text.has_staged_update());
    (void)validate_tag(tag);
    if (impl_->state->ruby && (tag.name == "chgmsg" || tag.name == "/chgmsg" || tag.name == "rt"))
        throw std::logic_error("message selection/linefeed during ruby collection is unsupported");
    if (tag.name == "chgmsg") {
        auto* joined = rollback ? rollback->data_.get() : nullptr;
        if (rollback && (!joined || joined->owner != impl_->owner || joined->state != impl_->state
            || joined->text_restored))
            throw std::logic_error("message selection requires its current text rollback");
        return impl_->change(tag, joined);
    }
    if (tag.name == "/chgmsg") return impl_->close(tag);
    if (tag.name == "print") return impl_->print(tag, options);
    if (tag.name == "ruby" || tag.name == "/ruby") return impl_->ruby(tag, options);
    if (tag.name == "link" || tag.name == "/link" || builtin_command_route(tag.name) == "linkenable" || tag.name == "linkdisable")
        return impl_->link(tag, options);
    if (tag.name == "rt") return impl_->linefeed(tag, options);
    if (tag.name == "scetween") return impl_->scetween(tag, options);
    if (tag.name == "scein" || tag.name == "sceout") {
        // The fixed native commands read no parameter fields; selection and
        // show/hide configuration belong to the current actual message owner.
        TextCommandEffects effects;
        if (options.record_history) effects.history = tag;
        (void)impl_->transition_alpha(tag.name == "scein");
        return effects;
    }
    if (tag.name == "indent" || tag.name == "indentmodify" || tag.name == "wordparts" || tag.name == "prohibit")
        return impl_->rules(tag, options);
    if (impl_->state->fonts().handles(tag.name)) return impl_->font(tag, options);
    throw std::invalid_argument("unsupported text layers command: " + tag.name);
}
OwnedTextTimeline& TextLayers::actual_timeline() {
    if (impl_->busy) throw std::logic_error("text layers borrowing during mutation is unsupported");
    return impl_->text;
}
const OwnedTextTimeline& TextLayers::actual_timeline() const {
    if (impl_->busy) throw std::logic_error("text layers borrowing during mutation is unsupported");
    return impl_->text;
}
TextAssignResult TextLayers::assign_tweens(const std::vector<TextAlphaTween>& specs, bool preserve_cursor) {
    Guard guard(impl_->busy, impl_->text.has_staged_update());
    const auto before = impl_->text.selected_layout();
    auto next = impl_->copy_selection();
    auto undo = impl_->text.stage_rollback();
    try {
        if (next->pages.at(before.id).observed) impl_->ready(*next);
        auto result = impl_->text.assign_tweens(specs, preserve_cursor);
        result.prepared_changed = result.prepared_changed || !before.prepared;
        if (!next->outgoing_layouts.empty() || !next->retained_layouts.empty())
            outgoing_budget(*next, impl_->text.stats().payload_bytes, impl_->limits);
        impl_->state = std::move(next);
        return result;
    } catch (...) {
        if (!impl_->text.rollback(std::move(undo))) std::terminate();
        throw;
    }
}
void TextLayers::prepare_text() {
    Guard guard(impl_->busy, impl_->text.has_staged_update());
    const auto owner=impl_->text.message_owner(impl_->text.selected_message());
    const auto current=impl_->state;
    if (std::fegetround()==FE_TONEAREST && impl_->ready_selection.lock()==current
        && impl_->ready_message.lock()==impl_->text.preview_state_key(owner)) {
        impl_->text.recheck_display_ready([&](std::size_t bytes){outgoing_budget(*current,bytes,impl_->limits);});
        return;
    }
    auto next = impl_->copy_selection();
    auto undo = impl_->text.stage_rollback();
    try {
        impl_->ready(*next);
        const auto& logical=next->pages.at(std::string(impl_->text.selected_message()));
        // Only a successful observed Ready can skip its repeat geometry
        // preparation. Actual mutable scenes and all actor/page budgets
        // are admitted again. A subsequent text edit revokes the stamp.
        impl_->ready_message.reset();impl_->ready_selection.reset();
        if (logical.observed && logical.observed->ready && std::fegetround()==FE_TONEAREST) {
            impl_->ready_message=impl_->text.preview_state_key(owner);
            impl_->ready_selection=next;
        }
        impl_->state = std::move(next);
    } catch (...) {
        if (!impl_->text.rollback(std::move(undo))) std::terminate();
        throw;
    }
}
TextAdvanceResult TextLayers::advance(std::uint64_t now) {
    Guard guard(impl_->busy, impl_->text.has_staged_update());
    return impl_->text.advance(now);
}
std::uint32_t TextLayers::selected_text_count() const {
    return impl_->text.selected_layout().next_glyph_id;
}
std::uint32_t TextLayers::selected_cursor() const {
    return impl_->text.selected_layout().cursor;
}
std::size_t TextLayers::selected_tween_count() const {
    return impl_->text.selected_layout().active_tweens;
}
bool TextLayers::was_tween_finished() const { return impl_->text.was_tween_finished(); }
bool TextLayers::was_clear_tween_finished() const {
    if (impl_->busy) throw std::logic_error("text layers clear query during mutation is unsupported");
    return impl_->text.was_clear_tween_finished();
}
std::size_t TextLayers::finish_tweens() {
    Guard guard(impl_->busy, impl_->text.has_staged_update());
    return impl_->text.finish_tweens();
}
std::vector<TextAlphaTween> TextLayers::tween_configuration(TextTweenConfiguration kind) const {
    if (impl_->busy) throw std::logic_error("text tween configuration read during mutation");
    const auto index = static_cast<std::size_t>(kind);
    if (index >= 4) throw std::invalid_argument("unknown text tween configuration");
    const auto found = impl_->state->tweens.read().find(impl_->text.selected_message());
    return found == impl_->state->tweens.read().end() ? std::vector<TextAlphaTween>{} : found->second[index];
}
TextAssignResult TextLayers::transition_alpha(bool restore) {
    return transition_alpha_effect(restore).assignment;
}
TextAlphaTransitionEffect TextLayers::transition_alpha_effect(bool restore) {
    Guard guard(impl_->busy, impl_->text.has_staged_update());
    const auto owner = impl_->text.message_owner(impl_->text.selected_message());
    const auto epoch = impl_->text.owner_page_generation(owner);
    if (!epoch) throw std::logic_error("alpha transition actual receiver is absent");
    const auto assignment = impl_->transition_alpha(restore);
    return {assignment, owner, *epoch, restore};
}
OwnedTextClear TextLayers::stage_clear_selected(const std::vector<TextAlphaTween>& clear_specs,
        std::shared_ptr<const TextWaitIconHolder> detach_wait_holder) {
    Guard guard(impl_->busy, impl_->text.has_staged_update());
    auto next = impl_->copy_selection();
    const auto message = std::string(impl_->text.selected_message());
    const auto owner = impl_->text.message_owner(message);
    next->links.erase(owner);
    if (detach_wait_holder) (void)detach_wait(*next, owner, detach_wait_holder.get());
    const auto font = next->fonts().current(message);
    next->edit_fonts().start_page(message);
    auto& page = next->pages.edit_page(message);
    TextClearPreparation preparation;
    preparation.logical_current_nonempty = page.observed
        ? observed_text_has_content(*page.observed)
        : impl_->text.owner_text_count(owner) != 0 || page.lines.size() > 1;
    preparation.ready_policy = page.observed || (!clear_specs.empty() && clear_specs.front().observed_float_alpha)
        ? TextReadyPolicy::ordinary_observed : TextReadyPolicy::ordinary;
    if (*preparation.logical_current_nonempty) {
        if (page.generation == std::numeric_limits<std::uint64_t>::max())
            throw std::overflow_error("text layout generation exhausted");
        auto observed = page.observed;
        if (!clear_specs.empty()) {
            if (observed && (!impl_->text.owner_prepared(owner) || !observed->ready)) {
                auto updated = std::make_shared<ObservedTextPage>(*observed);
                updated->ready = false;
                preparation.ready_positions = ready_observed_text(*updated, font, impl_->geometry);
                observed = std::move(updated);
            }
            if (observed) preparation.actual_blocks = actual_block_layouts(*observed);
            auto outgoing_page = page;
            outgoing_page.observed = observed;
            OutgoingTextLayout outgoing{std::move(outgoing_page), font, {}};
            const auto icon = next->wait_icons.find(owner);
            if (icon != next->wait_icons.end()) outgoing.wait_icon = icon->second;
            next->outgoing_layouts.insert_or_assign(owner, std::move(outgoing));
        } else next->outgoing_layouts.erase(owner);
        next->wait_icons.erase(owner);
        auto cleared = observed ? std::make_shared<ObservedTextPage>(*observed) : nullptr;
        if (cleared) clear_observed_text(*cleared, font, true);
        page = ContinuousTextPage{{ContinuousTextLine{}}, page.generation + 1, std::move(cleared)};
    }
    wait_budget(*next, impl_->limits);
    auto token = impl_->text.stage_clear_selected(clear_specs, preparation);
    impl_->bind_retirements(*next, token.retired_pages(), message, *impl_->state);
    outgoing_budget(*next, token.candidate_payload_bytes(), impl_->limits);
    token.extension_ = std::move(next);
    return token;
}
bool TextLayers::can_commit_clear(const OwnedTextClear& clear) const noexcept {
    return !impl_->busy && ((!impl_->font_resolver && !impl_->font_selector) || clear.extension_)
        && impl_->text.can_commit_clear(clear);
}
bool TextLayers::commit_clear(OwnedTextClear&& clear) noexcept {
    if (!can_commit_clear(clear)) return false;
    auto next = std::static_pointer_cast<const SelectionState>(clear.extension_);
    if (!impl_->text.commit_clear(std::move(clear))) return false;
    if (next) impl_->state = std::move(next);
    return true;
}
TextWaitIconEdit TextLayers::stage_wait_icon(TextOwnerId owner, std::optional<TextWaitIconLink> link) {
    Guard guard(impl_->busy, impl_->text.has_staged_update());
    if (!impl_->text.contains_owner(owner)) throw std::invalid_argument("wait icon text owner is absent");
    auto next = impl_->copy_selection();
    if (link) {
        if (!link->holder || link->holder->root == scene_root || !std::isfinite(link->holder_width)
            || link->holder_width < 0 || link->holder_width > 1000000)
            throw std::invalid_argument("wait icon requires a real typed holder and bounded logical width");
        const auto name = impl_->text.owner_name(owner);
        ContinuousTextPage* page;
        const FontStyle* font;
        if (name) {
            page = &next->pages.edit_page(*name); font = &next->fonts().current(*name);
            if (!page->observed && (impl_->text.owner_text_count(owner) || !empty_plain_page(*page) || impl_->provider))
                throw std::logic_error("wait attachment requires an observed page or an empty native-style owner");
        } else {
            auto retained = next->retained_layouts.find(owner);
            if (retained == next->retained_layouts.end())
                throw std::logic_error("retained wait owner lacks its actual layout and font");
            page = &retained->second.page; font = &retained->second.font;
            if (!page->observed)
                throw std::logic_error("retained wait attachment requires the actual observed layout");
        }
        auto observed = page->observed ? std::make_shared<ObservedTextPage>(*page->observed)
                                      : std::make_shared<ObservedTextPage>();
        auto placement = prepare_observed_wait_icon(*observed, *font, impl_->geometry, link->holder_width);
        const auto& block = observed->lines[placement.line_index].blocks[placement.block_index];
        WaitIconBinding binding{std::move(*link), placement, {}};
        if (!block.cells.empty()) binding.first_character = block.cells.front().id;
        if (placement.inserted_empty_block) {
            if (page->generation == std::numeric_limits<std::uint64_t>::max())
                throw std::overflow_error("text layout generation exhausted");
            ++page->generation;
        }
        page->observed = std::move(observed);
        next->wait_icons.insert_or_assign(owner, std::move(binding));
        wait_budget(*next, impl_->limits);
    } else (void)detach_wait(*next, owner);
    auto data = std::make_shared<TextWaitIconEdit::Data>();
    data->next = std::move(next);
    data->ready = impl_->text.stage_prepare_owner(owner, {}, impl_->text.owner_prepared(owner)
        ? TextReadyPolicy::geometry_only : TextReadyPolicy::invalidate);
    outgoing_budget(*data->next, data->ready.candidate_payload_bytes(), impl_->limits);
    TextWaitIconEdit result;
    result.owner_ = impl_->owner; result.data_ = std::move(data);
    impl_->pending_wait_icon = result.data_;
    return result;
}
TextWaitIconEdit TextLayers::stage_detach_wait_icon(TextOwnerId owner,
        std::shared_ptr<const TextWaitIconHolder> holder) {
    Guard guard(impl_->busy, impl_->text.has_staged_update());
    if (!holder || !impl_->text.contains_owner(owner))
        throw std::invalid_argument("wait detach requires the actual holder and text owner");
    auto next = impl_->copy_selection();
    (void)detach_wait(*next, owner, holder.get());
    auto data = std::make_shared<TextWaitIconEdit::Data>();
    data->next = std::move(next);
    data->ready = impl_->text.stage_prepare_owner(owner, {}, impl_->text.owner_prepared(owner)
        ? TextReadyPolicy::geometry_only : TextReadyPolicy::invalidate);
    outgoing_budget(*data->next, data->ready.candidate_payload_bytes(), impl_->limits);
    TextWaitIconEdit result;
    result.owner_ = impl_->owner; result.data_ = std::move(data);
    impl_->pending_wait_icon = result.data_;
    return result;
}
bool TextLayers::can_commit_wait_icon(const TextWaitIconEdit& edit) const noexcept {
    return !impl_->busy && edit.valid() && edit.owner_ == impl_->owner
        && impl_->pending_wait_icon.lock() == edit.data_
        && impl_->text.can_commit_prepare_owner(edit.data_->ready);
}
bool TextLayers::commit_wait_icon(TextWaitIconEdit&& edit) noexcept {
    if (!can_commit_wait_icon(edit)) return false;
    if (!impl_->text.commit_prepare_owner(std::move(edit.data_->ready))) std::terminate();
    impl_->state = std::move(edit.data_->next);
    impl_->pending_wait_icon.reset(); edit.data_.reset(); edit.owner_.reset();
    return true;
}
bool TextLayers::owner_has_wait_icon(TextOwnerId owner) const noexcept {
    if (!impl_->text.contains_owner(owner)) return false;
    const auto outgoing = impl_->state->outgoing_layouts.find(owner);
    return impl_->state->wait_icons.count(owner) != 0
        || (outgoing != impl_->state->outgoing_layouts.end() && outgoing->second.wait_icon);
}
bool TextLayers::owner_ready_for_draw(TextOwnerId owner) const noexcept {
    if (impl_->busy || impl_->text.has_staged_update() || !impl_->text.contains_owner(owner)
        || !impl_->text.owner_prepared(owner)) return false;
    const auto name = impl_->text.owner_name(owner);
    const ContinuousTextPage* page = nullptr;
    if (name) {
        const auto found = impl_->state->pages.find(*name);
        if (found != impl_->state->pages.end()) page = &found->second;
    } else {
        const auto found = impl_->state->retained_layouts.find(owner);
        if (found != impl_->state->retained_layouts.end()) page = &found->second.page;
    }
    return page && (!page->observed || page->observed->ready);
}
std::vector<TextWaitIconDraw> TextLayers::owner_wait_icon_draws(TextOwnerId owner) const {
    if (impl_->busy) throw std::logic_error("wait icon draw snapshot during text mutation");
    std::vector<TextWaitIconDraw> result;
    const auto append = [&](const ContinuousTextPage& page, const FontStyle& font,
                            const WaitIconBinding& binding, TextPagePhase phase) {
    if (!page.observed) throw std::logic_error("wait icon lost its actual observed layout");
    auto placement = binding.placement;
    if (binding.first_character) {
        bool found = false;
        for (std::size_t line = 0; line < page.observed->lines.size() && !found; ++line)
            for (std::size_t block = 0; block < page.observed->lines[line].blocks.size(); ++block) {
                const auto& cells = page.observed->lines[line].blocks[block].cells;
                if (!cells.empty() && cells.front().id == *binding.first_character) {
                    placement.line_index = line; placement.block_index = block; found = true; break;
                }
            }
        if (!found) throw std::logic_error("wait icon's actual character block was retired");
    }
    auto transform = observed_wait_icon_transform(*page.observed, placement);
    std::uint32_t block_id = std::uint32_t(placement.block_index);
    for (std::size_t i = 0; i < placement.line_index; ++i)
        block_id += std::uint32_t(page.observed->lines[i].blocks.size());
    const auto receivers = impl_->text.owner_actual_blocks(owner, phase);
    const auto receiver = std::find_if(receivers.begin(), receivers.end(), [&](const auto& block) { return block.layout.id == block_id; });
    double block_opacity = 1;
    if (receiver != receivers.end()) {
        if (receiver->character.scale_x <= 0 || receiver->character.scale_y <= 0) return;
        const auto& line = page.observed->lines[placement.line_index];
        transform = compose_affine(observed_line_transform(line), compose_affine(text_block_transform(receiver->character),
            {1, 0, 0, 1, placement.origin.x, placement.origin.y}));
        block_opacity = receiver->opacity;
    }
    const Point origin{transform.tx, transform.ty};
    (void)font;
    std::optional<std::uint32_t> last_character;
    for (std::size_t line = 0; line <= placement.line_index; ++line) {
        const auto& blocks = page.observed->lines[line].blocks;
        const auto end = line == placement.line_index ? placement.block_index + 1 : blocks.size();
        for (std::size_t block = 0; block < end; ++block)
            for (const auto* cells : {&blocks[block].cells, &blocks[block].ruby_cells})
                for (const auto& cell : *cells)
                    if (!last_character || cell.id > *last_character) last_character = cell.id;
    }
    // The prepared Scene publishes ordinary quads in actual character-ID
    // order. Whitespace/missing-font cells have no drawable command.
    const auto command_index = impl_->text.owner_drawable_prefix(owner, last_character, phase);
    result.push_back({binding.link.holder, origin, impl_->text.owner_clip(owner, phase),
                     placement.line_index, placement.block_index, command_index, transform, block_opacity});
    };
    const auto outgoing = impl_->state->outgoing_layouts.find(owner);
    if (outgoing != impl_->state->outgoing_layouts.end() && outgoing->second.wait_icon)
        append(outgoing->second.page, outgoing->second.font, *outgoing->second.wait_icon, TextPagePhase::outgoing);
    const auto binding = impl_->state->wait_icons.find(owner);
    if (binding != impl_->state->wait_icons.end()) {
        if (!impl_->text.owner_prepared(owner))
            throw std::logic_error("wait icon draw requires its actual glyph owner Ready");
        const auto name = impl_->text.owner_name(owner);
        const auto& page = name ? impl_->state->pages.find(*name)->second : impl_->state->retained_layouts.at(owner).page;
        const auto& font = name ? impl_->state->fonts().current(*name) : impl_->state->retained_layouts.at(owner).font;
        append(page, font, binding->second, TextPagePhase::current);
    }
    return result;
}
namespace {
bool same_text_envelope_object(const SceneLogicalEnvelopeObject& left, const SceneLogicalEnvelopeObject& right) noexcept {
    const auto& a = left.transform;
    const auto& b = right.transform;
    // A later object can diverge. The copied prefix must preserve signed zeros.
    const auto equal = [](double x, double y) {
        return x == y && (x != 0 || std::signbit(x) == std::signbit(y));
    };
    return left.parent == right.parent && left.contributes_rectangle == right.contributes_rectangle
        && equal(left.width,right.width) && equal(left.height,right.height)
        && equal(a.a,b.a) && equal(a.b,b.b) && equal(a.c,b.c) && equal(a.d,b.d)
        && equal(a.tx,b.tx) && equal(a.ty,b.ty);
}
class TextEnvelopeOutput {
public:
    explicit TextEnvelopeOutput(const std::shared_ptr<const SceneLogicalEnvelope>& installed) {
        // Leave unusually large previews on the allocating path so admission
        // observes the standard vector's actual capacity at the metadata limit.
        if (installed && installed->kind == SceneLogicalEnvelopeKind::text_current_page
            && installed->objects.size() <= 256
            && installed->objects.capacity() <= SceneLimits{}.max_envelope_bytes / sizeof(SceneLogicalEnvelopeObject))
            installed_ = installed;
    }
    std::size_t size() const noexcept { return count_; }
    std::uint32_t append(const SceneLogicalEnvelopeObject& object) {
        if (result_ || !installed_ || count_ >= installed_->objects.size()
            || !same_text_envelope_object(installed_->objects[count_], object)) {
            materialize();
            result_->objects.push_back(object);
        }
        return static_cast<std::uint32_t>(count_++);
    }
    std::shared_ptr<const SceneLogicalEnvelope> finish() {
        if (!result_ && installed_ && count_ == installed_->objects.size()) return installed_;
        materialize();
        if (result_->objects.capacity() > SceneLimits{}.max_envelope_bytes / sizeof(SceneLogicalEnvelopeObject))
            throw std::length_error("text logical envelope metadata budget exceeded");
        return detail::immutable_envelope(std::move(*result_));
    }
private:
    void materialize() {
        if (result_) return;
        result_.emplace();
        result_->kind = SceneLogicalEnvelopeKind::text_current_page;
        for (std::size_t i = 0; i < count_; ++i) result_->objects.push_back(installed_->objects[i]);
    }
    std::shared_ptr<const SceneLogicalEnvelope> installed_;
    std::optional<SceneLogicalEnvelope> result_;
    std::size_t count_ = 0;
};
}

std::shared_ptr<const SceneLogicalEnvelope> TextLayers::owner_logical_envelope(TextOwnerId owner,
        bool publish_ready) const {
    return owner_logical_envelope(owner, publish_ready, {});
}
std::shared_ptr<const SceneLogicalEnvelope> TextLayers::owner_logical_envelope(TextOwnerId owner,
        bool publish_ready, const std::shared_ptr<const SceneLogicalEnvelope>& installed) const {
    Guard guard(impl_->busy, impl_->text.has_staged_update());
    auto& receipt=impl_->previews[owner%impl_->previews.size()];
    if (!publish_ready && installed && receipt.owner==owner && receipt.output.lock()==installed
        && receipt.selection.lock()==impl_->state && std::fegetround()==FE_TONEAREST) {
        const auto layout=impl_->text.preview_layout_revision();
        const auto glyphs=impl_->text.preview_glyph_revision();
        if (layout && layout==receipt.layout_revision && receipt.fixed_children &&
            (receipt.children.empty() || (glyphs && glyphs==receipt.glyph_revision))) {
            return installed;
        }
        bool fixed=false;
        if (impl_->text.matches_preview(owner,receipt.name,receipt.message.lock(),receipt.children,fixed)) {
            receipt.fixed_children=fixed;receipt.glyph_revision=glyphs;
            receipt.layout_revision=layout;
            return installed;
        }
    }
    const auto info = impl_->text.owner_page_info(owner);
    if (!info) throw std::invalid_argument("logical envelope text owner is absent");
    const auto name = info->name;
    const auto retained = impl_->state->retained_layouts.find(owner);
    const auto& page = name ? impl_->state->pages.find(*name)->second
        : retained != impl_->state->retained_layouts.end() ? retained->second.page
        : throw std::logic_error("logical envelope owner lacks its actual layout");
    const auto& font = name ? impl_->state->fonts().current(*name) : retained->second.font;
    TextEnvelopeOutput output(installed);
    if (!page.observed) {
        if (info->characters || !empty_plain_page(page)) return {};
        return output.finish(); // A known empty logical page, never a fabricated rectangle.
    }
    if (std::fegetround() != FE_TONEAREST)
        throw std::invalid_argument("observed text envelope requires nearest-even rounding");
    const bool prepared = info->prepared;
    const bool cacheable=!publish_ready && info->characters<=32;
    const auto key=cacheable?impl_->text.preview_state_key(owner):std::shared_ptr<const void>{};
    // For ready text, the original evaluation uses the observed page and
    // live character/child geometry. Other messages may have changed selection.
    bool fixed=false;
    if (cacheable && installed && receipt.owner==owner && receipt.output.lock()==installed
        && prepared && page.observed->ready && receipt.ready_page.lock()==page.observed
        && receipt.message.lock()==key && impl_->text.matches_preview(owner,receipt.name,key,receipt.children,fixed)) {
        receipt.selection=impl_->state;
        receipt.fixed_children=fixed;receipt.glyph_revision=impl_->text.preview_glyph_revision();
        receipt.layout_revision=impl_->text.preview_layout_revision();
        return installed;
    }
    std::shared_ptr<ObservedTextPage> unready;
    std::vector<TextGlyphPosition> positions;
    if (!prepared || !page.observed->ready) {
        unready = std::make_shared<ObservedTextPage>(*page.observed);
        unready->ready = false;
        positions = ready_observed_text(*unready, font, impl_->geometry);
    }
    const auto& observed = unready ? *unready : *page.observed;
    if (std::any_of(observed.lines.begin(), observed.lines.end(),
                    [](const auto& line) { return !line.ready_origin_known; })) return {};
    const auto actual_layouts = actual_block_layouts(observed);
    const auto receivers = impl_->text.preview_actual_blocks(owner, actual_layouts);
    const auto glyphs = impl_->text.borrow_logical_characters(owner);
    const auto value = [](double input) {
        const float result = static_cast<float>(input);
        if (!std::isfinite(result)) throw std::invalid_argument("text envelope requires finite binary32 geometry");
        return result;
    };
    const auto object = [&](std::uint32_t parent, double width, double height, bool rectangle, auto transform) {
        SceneLogicalEnvelopeObject next;
        next.parent = parent;
        next.width = value(width);
        next.height = value(height);
        next.contributes_rectangle = rectangle;
        if (output.size() >= SceneLimits{}.max_envelope_objects)
            throw std::length_error("text logical envelope object budget exceeded");
        next.transform = transform();
        return output.append(next);
    };
    std::size_t receiver_index = 0;
    for (const auto& line : observed.lines) {
        const auto line_id = object(UINT32_MAX, 0, 0, false, [&] { return observed_line_transform(line); });
        for (const auto& block : line.blocks) {
            const auto block_id = object(line_id, block.width, block.height, true, [&] {
                return text_block_transform(receivers.at(receiver_index++).character);
            });
            const auto characters = [&](const auto& cells, float y) {
            for (const auto& cell : cells) {
                if (cell.id >= glyphs.size()) throw std::logic_error("logical envelope lost its actual character");
                const auto& target = glyphs[cell.id];
                const auto& input = *target.input;
                if (input.advance_only || input.missing_font) continue;
                if (!input.glyph.image) throw std::logic_error("logical envelope character has no actual display object");
                const auto character = object(block_id, 0, 0, false, [&] {
                    auto affine = text_character_transform(prepared ? *target.character : input.birth_character, input.glyph);
                    affine.tx += cell.local_x; affine.ty += y;
                    return affine;
                });
                // The actual held glyph child supplies both its logical size
                // and then-live affine; no stale prepared property snapshot.
                if (!target.child) throw std::logic_error("logical envelope character lacks its actual child owner");
                const auto property = target.child->property(false);
                const auto* child_value = property.value_readonly();
                if (!child_value) throw std::logic_error("logical envelope glyph has no current property");
                const auto& node = child_value->node;
                const auto bounds = node.logical_bounds();
                object(character, bounds.width, bounds.height, true, [&] {
                    return compose_affine(node.properties.transform, {1, 0, 0, 1, bounds.x, bounds.y});
                });
            }
            };
            characters(block.cells, block.main_y); characters(block.ruby_cells, block.ruby_y);
        }
    }
    const auto result = output.finish();
    if (cacheable && detail::envelope_is_immutable(result)) {
        // Clear the weak result before modifying scratch. A failed capture
        // or an exception cannot qualify a partially replaced stamp.
        receipt.output.reset();
        if (impl_->text.capture_preview_children(owner,receipt.children,receipt.fixed_children)) {
            receipt.layout_revision=impl_->text.preview_layout_revision();
            receipt.glyph_revision=impl_->text.preview_glyph_revision();
            try {
                receipt.name=name ? std::optional<std::string>(std::string(*name)) : std::nullopt;
                receipt.owner=owner;
                receipt.ready_page=prepared && page.observed->ready ? page.observed : nullptr;
                receipt.selection=impl_->state;receipt.message=key;receipt.output=result;
            } catch (const std::bad_alloc&) {
                receipt.output.reset();
            }
        }
    }
    if (publish_ready && unready) {
        auto next = impl_->copy_selection();
        if (name) next->pages.edit_page(*name).observed = unready;
        else next->retained_layouts.find(owner)->second.page.observed = unready;
        auto ready = impl_->text.stage_prepare_owner(owner, positions,
            prepared ? TextReadyPolicy::geometry_only : TextReadyPolicy::ordinary_observed,
            actual_layouts);
        outgoing_budget(*next, ready.candidate_payload_bytes(), impl_->limits);
        if (!impl_->text.can_commit_prepare_owner(ready) || !impl_->text.commit_prepare_owner(std::move(ready)))
            std::terminate();
        const auto link = next->links.find(owner);
        if (link != next->links.end()) link->second.collecting.reset();
        impl_->state = std::move(next);
    }
    return result;
}
bool TextLayers::owner_has_logical_polygon_hierarchy(TextOwnerId owner) const {
    if (impl_->busy || impl_->text.has_staged_update())
        throw std::logic_error("logical polygon support query during text mutation is unsupported");
    if (!impl_->text.contains_owner(owner)) throw std::invalid_argument("logical polygon support owner is absent");
    const auto name = impl_->text.owner_name(owner);
    const auto retained = impl_->state->retained_layouts.find(owner);
    const auto& page = name ? impl_->state->pages.at(std::string(*name))
        : retained != impl_->state->retained_layouts.end() ? retained->second.page
        : throw std::logic_error("logical polygon support owner has no retained layout");
    if (!page.observed) return impl_->text.owner_text_count(owner) == 0 && empty_plain_page(page);
    return !page.observed->ready || std::all_of(page.observed->lines.begin(), page.observed->lines.end(),
        [](const auto& line) { return line.ready_origin_known; });
}
std::vector<TextPolygon> TextLayers::owner_polygons(TextOwnerId owner, Affine2D parent,
    Affine2D own, bool skip_own) const {
    validate_affine(parent); validate_affine(own);
    // Runtime supplies the actual outer selected property. skip-own omits
    // that property only; all descendant transforms remain actual consumers.
    const auto transform = skip_own ? parent : compose_affine(parent, own);
    const auto envelope = owner_logical_envelope(owner);
    if (!envelope) throw std::logic_error("Text polygon collection requires its actual observed logical hierarchy");
    std::vector<Affine2D> matrices; matrices.reserve(envelope->objects.size());
    std::vector<TextPolygon> result; result.reserve(envelope->objects.size());
    for (const auto& object : envelope->objects) {
        if (object.parent != UINT32_MAX && object.parent >= matrices.size())
            throw std::logic_error("Text polygon logical parent is not earlier in the hierarchy");
        const auto parent = object.parent == UINT32_MAX ? transform : matrices[object.parent];
        const auto current = compose_affine(parent, object.transform); matrices.push_back(current);
        if (!object.contributes_rectangle || object.width == 0 || object.height == 0) continue;
        result.push_back(make_text_polygon(0, 0, static_cast<float>(object.width) - 1,
            static_cast<float>(object.height) - 1, current));
    }
    return result;
}
std::vector<TextCharacterGeometry> TextLayers::owner_character_geometry(TextOwnerId owner) const {
    // The shared Ready producer publishes layout and birth state together.
    // This read does not select the message, consume a cursor or anchor time.
    (void)owner_logical_envelope(owner);
    if (!impl_->text.owner_prepared(owner)) {
        Guard guard(impl_->busy, impl_->text.has_staged_update());
        auto next = impl_->copy_selection();
        auto undo = impl_->text.stage_rollback();
        try {
            const auto name = impl_->text.owner_name(owner);
            if (name) impl_->ready_owner(owner, next->pages.edit_page(*name), next->fonts().current(*name), false, next.get());
            else {
                auto& retained = next->retained_layouts.at(owner);
                impl_->ready_owner(owner, retained.page, retained.font, false, next.get());
            }
            const auto link = next->links.find(owner);
            if (link != next->links.end()) link->second.collecting.reset();
            impl_->state = std::move(next);
        } catch (...) {
            if (!impl_->text.rollback(std::move(undo))) std::terminate();
            throw;
        }
    }
    return impl_->text.owner_character_geometry(owner);
}
std::vector<TextMessageIdentity> TextLayers::message_identities() const {
    if (impl_->busy) throw std::logic_error("message identity query during text mutation is unsupported");
    std::vector<TextMessageIdentity> result;
    result.reserve(impl_->state->layered.read().size());
    for (const auto& message : impl_->state->layered.read())
        result.push_back({message.first, impl_->text.message_owner(message.first), message.second});
    return result;
}
bool TextLayers::message_is_current(std::string_view message, TextOwnerId owner, bool layered) const {
    if (impl_->busy) throw std::logic_error("message identity query during text mutation is unsupported");
    const auto found = impl_->state->layered.read().find(message);
    return found != impl_->state->layered.read().end() && found->second == layered
        && impl_->text.message_owner(found->first) == owner;
}
std::vector<TextLinkId> TextLayers::owner_link_identities(TextOwnerId owner) const {
    if (impl_->busy) throw std::logic_error("link identity query during text mutation is unsupported");
    if (!impl_->text.contains_owner(owner)) throw std::invalid_argument("link text owner is absent");
    std::vector<TextLinkId> result;
    const auto page = impl_->state->links.find(owner);
    if (page != impl_->state->links.end()) {
        result.reserve(page->second.links.size());
        for (const auto& link : page->second.links) result.push_back(link.info.id);
    }
    return result;
}
std::vector<TextLinkCharacters> TextLayers::owner_link_characters(TextOwnerId owner) const {
    if (impl_->busy) throw std::logic_error("link character query during text mutation is unsupported");
    if (!impl_->text.contains_owner(owner)) throw std::invalid_argument("link text owner is absent");
    std::vector<TextLinkCharacters> result;
    const auto page = impl_->state->links.find(owner);
    if (page != impl_->state->links.end()) {
        result.reserve(page->second.links.size());
        for (const auto& link : page->second.links)
            result.push_back({link.info.id, link.info.characters, link.info.enabled});
    }
    return result;
}
std::vector<TextLinkInfo> TextLayers::owner_links(TextOwnerId owner) const {
    if (impl_->busy) throw std::logic_error("link query during text mutation is unsupported");
    if (!impl_->text.contains_owner(owner)) throw std::invalid_argument("link text owner is absent");
    std::vector<TextLinkInfo> result;
    const auto page = impl_->state->links.find(owner);
    if (page != impl_->state->links.end())
        for (const auto& link : page->second.links) result.push_back(link.info);
    return result;
}
void TextLayers::set_link_callbacks(TextOwnerId owner, TextLinkId link,
    const TextLinkCallbacks& callbacks) {
    Guard guard(impl_->busy, impl_->text.has_staged_update());
    if (!impl_->text.contains_owner(owner)) throw std::invalid_argument("link callback owner is absent");
    auto next = impl_->copy_selection();
    const auto page = next->links.find(owner);
    if (page == next->links.end()) throw std::invalid_argument("link callback group is absent");
    const auto group = std::find_if(page->second.links.begin(), page->second.links.end(),
        [&](const auto& item) { return item.info.id == link; });
    if (group == page->second.links.end()) throw std::invalid_argument("link callback identity is stale or foreign");
    auto copied = callbacks.clone();
    group->callbacks = copied.empty() ? nullptr : std::make_shared<TextLinkCallbacks>(std::move(copied));
    link_budget(*next, impl_->limits);
    impl_->state = std::move(next);
}
bool TextLayers::has_generic_link_callbacks() const noexcept {
    for (const auto& page : impl_->state->links)
        for (const auto& link : page.second.links)
            if (link.callbacks && !link.callbacks->empty()) return true;
    return false;
}
std::vector<TextLinkDispatch> TextLayers::consume_link_input(TextOwnerId owner,
    const std::vector<TextLinkInput>& input) {
    Guard guard(impl_->busy, impl_->text.has_staged_update());
    if (!impl_->text.contains_owner(owner)) throw std::invalid_argument("link text owner is absent");
    std::map<TextLinkId, TextLinkInput> observed;
    for (const auto& sample : input)
        if (!sample.id || !observed.emplace(sample.id, sample).second)
            throw std::invalid_argument("link input requires unique nonzero identities");
    auto next = impl_->copy_selection();
    const auto page = next->links.find(owner);
    if (page == next->links.end()) {
        if (!input.empty()) throw std::invalid_argument("link input targets an owner without links");
        return {};
    }
    for (const auto& sample : input)
        if (std::none_of(page->second.links.begin(), page->second.links.end(),
                        [&](const auto& link) { return link.info.id == sample.id; }))
            throw std::invalid_argument("link input contains a stale or foreign identity");
    std::vector<TextLinkDispatch> events;
    auto undo = impl_->text.stage_rollback();
    try {
        for (auto& link : page->second.links) {
            const auto sample = observed.find(link.info.id);
            const bool inside = link.info.enabled && sample != observed.end() && sample->second.inside;
            const bool clicked = inside && sample->second.activate;
            if (clicked) {
                // Native click dispatch disables every link before the full
                // event. Color emphasis persists; square is canceled to zero.
                for (auto& other : page->second.links) {
                    other.info.enabled = false;
                    if (other.square) {
                        impl_->text.change_square_emphasis(owner, other.info.characters, TextSquareEmphasis::cancel);
                    }
                }
                link.info.hovered = false;
                events.push_back({owner, link.info.id, TextLinkEventType::click, link.info.event,
                    link.callbacks ? link.callbacks->click : OwnedEventCallback{}});
                break;
            }
            if (inside && !link.info.hovered) {
                link.info.hovered = true;
                if (link.square) impl_->text.change_square_emphasis(owner, link.info.characters, TextSquareEmphasis::begin);
                else impl_->text.set_character_emphasis(owner, link.info.characters, true);
                if (link.callbacks && link.callbacks->rollover)
                    events.push_back({owner, link.info.id, TextLinkEventType::rollover, {}, link.callbacks->rollover});
            } else if (!inside && link.info.hovered) {
                link.info.hovered = false;
                if (link.square) {
                    impl_->text.change_square_emphasis(owner, link.info.characters, TextSquareEmphasis::end);
                } else impl_->text.set_character_emphasis(owner, link.info.characters, false);
                if (link.callbacks && link.callbacks->rollout)
                    events.push_back({owner, link.info.id, TextLinkEventType::rollout, {}, link.callbacks->rollout});
            }
        }
        impl_->state = std::move(next); return events;
    } catch (...) {
        if (!impl_->text.rollback(std::move(undo))) std::terminate();
        throw;
    }
}
std::vector<ScriptTag> TextLayers::apply_link_input(TextOwnerId owner,
    const std::vector<TextLinkInput>& input) {
    // Legacy callers consume only tag events. Refuse generic groups before
    // changing flags; Runtime must use the typed dispatcher for this domain.
    const auto page = impl_->state->links.find(owner);
    if (page != impl_->state->links.end())
        for (const auto& link : page->second.links)
            if (link.callbacks && !link.callbacks->empty())
                throw std::invalid_argument("generic Link callbacks require the typed dispatch route");
    auto dispatched = consume_link_input(owner, input);
    std::vector<ScriptTag> result;
    result.reserve(dispatched.size());
    for (auto& event : dispatched) result.push_back(std::move(event.event));
    return result;
}
void TextLayers::collect_retired(const std::vector<TextOwnerId>& retained) {
    collect_retired(retained.data(), retained.size());
}
void TextLayers::collect_retired(const TextOwnerId* retained, std::size_t count) noexcept {
    if (impl_->busy || impl_->text.has_staged_update()) std::terminate();
    impl_->text.collect_retired(retained, count);
    // Payloads are constructed mutable and exposed only through const views.
    // A unique value may erase dead metadata without allocation. Shared undo
    // views keep their original state; the next fallible COW mutation prunes
    // the live candidate instead, preserving exact rollback authority.
    if (impl_->state.use_count() == 1)
        prune_retired_layouts(const_cast<SelectionState&>(*impl_->state), impl_->text);
}
DrawList TextLayers::owner_draw_list(TextOwnerId owner, unsigned width, unsigned height) const {
    Guard guard(impl_->busy, impl_->text.has_staged_update());
    const auto named = impl_->state->retained_layouts.find(owner);
    const auto name = impl_->text.owner_name(owner);
    const auto* actual_page = name
        ? &impl_->state->pages.find(*name)->second
        : named != impl_->state->retained_layouts.end() ? &named->second.page : nullptr;
    if (!actual_page) throw std::logic_error("text owner lacks captured layout preparation");
    if (impl_->text.owner_prepared(owner) && (!actual_page->observed || actual_page->observed->ready))
        return impl_->text.owner_draw_list(owner, width, height);
    auto next = impl_->copy_selection();
    auto undo = impl_->text.stage_rollback();
    try {
        if (name) {
            impl_->ready_owner(owner, next->pages.edit_page(*name), next->fonts().current(*name), false, next.get());
        } else {
            const auto retired = next->retained_layouts.find(owner);
            if (retired == next->retained_layouts.end())
                throw std::logic_error("retained text owner lacks captured layout preparation");
            impl_->ready_owner(owner, retired->second.page, retired->second.font, false, next.get());
        }
        const auto link = next->links.find(owner);
        if (link != next->links.end()) link->second.collecting.reset();
        auto result = impl_->text.owner_draw_list(owner, width, height);
        impl_->state = std::move(next);
        return result;
    } catch (...) {
        if (!impl_->text.rollback(std::move(undo))) std::terminate();
        throw;
    }
}
DrawList TextLayers::draw_list(unsigned width, unsigned height, Color clear) const {
    return impl_->text.draw_list(width, height, clear);
}
TextRetainedInventoryBound TextLayers::retained_inventory_bound() const noexcept {
    return impl_->text.retained_inventory_bound();
}
TextRetainedInventory TextLayers::retained_inventory() const {
    if (impl_->busy || impl_->text.has_staged_update() || !impl_->pending_wait_icon.expired())
        throw std::logic_error("retained inventory requires idle committed TextLayers values");
    auto result = impl_->text.retained_inventory();
    result.metadata_payload_bytes += outgoing_budget(*impl_->state,
        result.metadata_payload_bytes, impl_->limits, true);
    return result;
}
std::vector<TextLayers::OverlayPage> TextLayers::draw_overlay_pages(bool include) const {
    // Keep the complete text budget check (including external glyph cells).
    // A draw needs only the identities of unlayered pages with a producer.
    (void)impl_->text.stats();
    std::vector<OverlayPage> pages;
    if (include) {
        const auto selected=impl_->text.selected_message();
        impl_->text.visit_draw_pages([&](std::string_view name,TextOwnerId owner,bool content) {
            const auto layer=impl_->state->layered.read().find(name);
            if (layer==impl_->state->layered.read().end()) throw std::out_of_range("text layer state missing");
            if (!layer->second && (content || owner_has_wait_icon(owner))) pages.push_back({owner,name==selected});
        });
    }
    return pages;
}
TextLayersSnapshot TextLayers::snapshot() const {
    TextLayersSnapshot result{impl_->text.snapshot(), impl_->state->stack, impl_->state->fonts(),
        impl_->state->layered.read(), {}, impl_->state->tweens.read(), impl_->state->tween_presence.read()};
    for (const auto& entry : impl_->state->backends.read()) result.backends.emplace(entry.first, entry.second.snapshot());
    return result;
}
void TextLayers::validate_bows_configuration(const std::vector<std::string>& stack,
    const TextTweenBanks& tweens, const TextTweenBankPresence& presence) const {
    if (impl_->busy || impl_->text.has_staged_update())
        throw std::logic_error("BOWS text configuration during text mutation");
    if (stack.size() > impl_->limits.max_stack) throw std::length_error("BOWS message stack exceeds limit");
    if (tweens.size() > impl_->limits.owned.max_messages)
        throw std::length_error("BOWS text tween message count exceeds limit");
    std::size_t bytes = 0;
    for (const auto& name : stack) {
        if (name.find('\0') != name.npos || name.size() > impl_->limits.owned.max_name_bytes
            || name.size() > impl_->limits.max_stack_bytes - bytes)
            throw std::invalid_argument("invalid BOWS message stack");
        bytes += name.size();
    }
    for (const auto& item : tweens) {
        if (item.first.find('\0') != item.first.npos || item.first.size() > impl_->limits.owned.max_name_bytes)
            throw std::invalid_argument("invalid BOWS text tween name");
        const auto flags = presence.find(item.first);
        if (flags == presence.end()) throw std::invalid_argument("BOWS text tween presence is missing");
        for (std::size_t kind = 0; kind < item.second.size(); ++kind) {
            const auto& bank = item.second[kind];
            if (bank.size() > 8 || (!flags->second[kind] && !bank.empty()))
                throw std::invalid_argument("invalid BOWS text tween bank");
            for (const auto& spec : bank) {
                if (!std::isfinite(spec.delta) || std::abs(spec.delta) > 1000000
                    || spec.duration > INT32_MAX || spec.glyph_delay > INT32_MAX
                    || spec.property > TextTweenProperty::rotate
                    || static_cast<std::uint32_t>(spec.ease) > 31 || spec.yoyo < -1
                    || !spec.observed_float_alpha
                    || spec.direction != ((kind == 1 || kind == 3)
                        ? TextAlphaDirection::to_offset : TextAlphaDirection::from_offset))
                    throw std::invalid_argument("unsupported BOWS text tween configuration");
            }
        }
    }
    if (presence.size() != tweens.size()) throw std::invalid_argument("BOWS text tween presence differs");
}
void TextLayers::restore_bows_configuration(const std::vector<std::string>& stack,
    const TextTweenBanks& tweens, const TextTweenBankPresence& presence) {
    validate_bows_configuration(stack, tweens, presence);
    Guard guard(impl_->busy, impl_->text.has_staged_update());
    auto next = impl_->copy_selection();
    next->stack = stack;
    next->tweens.edit() = tweens;
    next->tween_presence.edit() = presence;
    impl_->state = std::move(next);
}
void TextLayers::restore_bows_fonts(const std::optional<FontStyle>& defaults,
        const std::map<std::string, FontStack, std::less<>>& stacks) {
    if (!defaults && stacks.empty()) return;
    Guard guard(impl_->busy, impl_->text.has_staged_update());
    auto next = impl_->copy_selection();
    auto state = impl_->state->fonts().export_portable_state();
    if (defaults) state.defaults = *defaults;
    for (const auto& [name, stack] : stacks) {
        if (!impl_->state->pages.count(name) || stack.empty())
            throw std::invalid_argument("BOWS font stack has no matching text receiver");
        state.messages.insert_or_assign(name, PortableFontStacks{stack, stack});
    }
    next->edit_fonts().import_portable_state(state);
    impl_->state = std::move(next);
}

TextLogicalMetrics TextLayers::selected_logical_metrics() const {
    if (impl_->busy) throw std::logic_error("message metric read during text mutation");
    const auto name = impl_->text.selected_message();
    const auto& page = impl_->state->pages.find(name)->second;
    if (page.observed) return observed_text_metrics(*page.observed);
    if (impl_->text.owner_text_count(impl_->text.message_owner(name)))
        throw std::logic_error("message metrics require an evidenced logical block layout");
    if (empty_plain_page(page)) return {};
    throw std::logic_error("message metrics require an evidenced logical block layout");
}
std::vector<FontStyle> TextLayers::page_start_fonts() const {
    return impl_->state->fonts().page_start(impl_->text.selected_message());
}
std::vector<FontStyle> TextLayers::page_start_fonts(std::string_view message) const {
    if (impl_->busy) throw std::logic_error("font baseline query during text mutation");
    return impl_->state->fonts().page_start(message);
}
void TextLayers::restore_page_fonts(const FontStack& fonts) {
    Guard guard(impl_->busy, impl_->text.has_staged_update());
    const auto name = impl_->text.selected_message();
    const auto owner = impl_->text.message_owner(name);
    const auto& page = impl_->state->pages.at(std::string(name));
    const auto links = impl_->state->links.find(owner);
    const auto canonical_observed_empty = [&] {
        if (!page.observed) return true;
        const auto& observed = *page.observed;
        if (observed.lines.size() != 1 || observed.completed_height != 0
            || !observed.indent_widths.empty() || !observed.indent_closers.empty()) return false;
        const auto& line = observed.lines.front();
        return line.blocks.empty() && line.characters == 0 && line.width == 0 && line.height == 0;
    };
    if (impl_->state->ruby || (links != impl_->state->links.end() && links->second.collecting)
        || impl_->state->wait_icons.count(owner) || impl_->text.owner_text_count(owner)
        || !impl_->text.owner_current_blocks(owner).empty()
        || !impl_->text.owner_actual_blocks(owner, TextPagePhase::current).empty()
        || !empty_plain_page(page) || !canonical_observed_empty())
        throw std::logic_error("history font seeding requires an empty private text page");
    // Clear's block-free observed shell carries rules, not cached font metrics.
    // Retain that actual shell and its epoch; the next real Print/Ready consumes
    // the new selected font stack. OUT and retired font/layout leases stay held.
    auto next = impl_->copy_selection();
    next->edit_fonts().restore_page_fonts(name, fonts);
    impl_->state = std::move(next);
}
bool TextLayers::has_layout_state() const {
    if (impl_->state->ruby || !impl_->state->links.empty() || !impl_->state->outgoing_layouts.empty()) return true;
    for (const auto& entry : impl_->state->tweens.read())
        for (const auto& table : entry.second) if (!table.empty()) return true;
    for (const auto& entry : impl_->state->layered.read()) if (entry.second) return true;
    if (impl_->state->fonts().has_nondefault_state()) return true;
    if (!impl_->state->backends.read().empty()) return true;
    for (const auto& entry : impl_->state->pages)
        if (entry.second.observed || entry.second.lines.size() != 1 || entry.second.lines.front().height != 0) return true;
    return false;
}
bool TextLayers::continuous_layout_enabled() const noexcept { return bool(impl_->font_resolver) || bool(impl_->font_selector); }
TextLayersRollback TextLayers::stage_rollback() const {
    return stage_rollback_for(nullptr);
}
TextLayersRollback TextLayers::stage_rollback_for(const ScriptTag* command) const {
    if (impl_->busy || impl_->text.has_staged_update()) throw std::logic_error("text layers undo during mutation/update");
    TextLayersRollback token;
    token.data_ = std::make_unique<TextLayersRollback::Data>();
    auto& undo = *token.data_;
    undo.state = impl_->state;
    undo.owner = impl_->owner;
    if (command) {
        const auto& name = command->name;
        const bool formatting = impl_->state->fonts().handles(name)
            || name == "indent" || name == "indentmodify" || name == "wordparts" || name == "prohibit";
        const auto id = command->parameters.find("id");
        const bool existing_selection = name == "/chgmsg"
            || (name == "chgmsg" && id != command->parameters.end()
                && command->parameters.count("layered") == 0 && impl_->state->pages.count(id->second));
        if (formatting || existing_selection) {
            // Formatting cannot change the active renderer. A nonempty page
            // still admits the same borrowed glyph state before applying it.
            if (!formatting || !impl_->text.has_empty_rollback_scene())
                undo.text.emplace(impl_->text.stage_rollback(OwnedTextTimeline::UndoScope::selection));
            return token;
        }
    }
    undo.text.emplace(impl_->text.stage_rollback());
    return token;
}
bool TextLayers::rollback(TextLayersRollback&& token) noexcept {
    if (impl_->busy || !token.data_ || token.data_->owner != impl_->owner) return false;
    if (token.data_->text && !token.data_->text_restored && !impl_->text.rollback(std::move(*token.data_->text))) return false;
    impl_->state = std::move(token.data_->state); token.data_.reset();
    return true;
}
TextLayersCheckpoint TextLayers::export_checkpoint() const {
    if (impl_->busy) throw std::logic_error("text layers checkpoint during mutation is unsupported");
    if (!impl_->state->wait_icons.empty())
        throw std::logic_error("text checkpoint with process-local wait attachments is unsupported");
    TextLayersCheckpoint result;
    auto data = std::make_shared<TextLayersCheckpoint::Data>();
    data->text = impl_->text.export_checkpoint();
    data->selection = impl_->state;
    result.owner_ = impl_->owner;
    result.data_ = std::move(data);
    return result;
}
void TextLayers::restore_checkpoint(const TextLayersCheckpoint& checkpoint) {
    Guard guard(impl_->busy, impl_->text.has_staged_update());
    if (!impl_->state->wait_icons.empty())
        throw std::logic_error("text restore with process-local wait attachments is unsupported");
    if (!checkpoint.valid() || checkpoint.owner_ != impl_->owner)
        throw std::invalid_argument("text layers checkpoint belongs to another owner");
    impl_->text.restore_checkpoint(checkpoint.data_->text);
    impl_->state = checkpoint.data_->selection;
}

class PortableTextAccess {
    static PortableContinuousTextPage page(const ContinuousTextPage& source) {
        PortableContinuousTextPage result{source.lines, source.generation, {}};
        if (source.observed) result.observed = *source.observed;
        return result;
    }
    static ContinuousTextPage page(const PortableContinuousTextPage& source) {
        return {source.lines, source.generation, source.observed
            ? std::make_shared<const ObservedTextPage>(*source.observed) : nullptr};
    }
    static PortableTextLayoutMode mode(const TextLayers::Impl& source) noexcept {
        return source.provider ? PortableTextLayoutMode::provider : source.font_resolver ? PortableTextLayoutMode::resolver
            : source.font_selector ? PortableTextLayoutMode::selector : PortableTextLayoutMode::none;
    }
public:
    static PortableTextState capture(const TextLayers& target, PortableImageCapture& images,
            const FreeTypeFont* fonts, PortableTextCaptureBindings* captured, TextLayersLimits limits) {
        auto& source = *target.impl_;
        Guard guard(source.busy, source.text.has_staged_update());
        if (!source.state->empty_providers.empty())
            throw std::logic_error("portable Text has no per-owner empty-provider field");
        if (!source.state->wait_icons.empty())
            throw std::logic_error("portable text cannot omit an active wait attachment");
        if (source.state->ruby) throw std::logic_error("portable text cannot omit an open ruby collection");
        for (const auto& entry : source.state->links) {
            if (entry.second.collecting) throw std::logic_error("portable Text cannot omit an open Link collector");
            for (const auto& link : entry.second.links)
                if (link.callbacks && !link.callbacks->empty())
                    throw std::logic_error("portable Text cannot omit an owning Link callback");
        }
        for (const auto& item : source.state->outgoing_layouts) if (item.second.wait_icon)
            throw std::logic_error("portable text cannot omit an outgoing wait attachment");
        PortableImageCapture::RollbackGuard images_rollback(images); PortableTextCaptureBindings next_capture;
        PortableTextState result;
        result.text = source.text.export_portable_state(images, next_capture);
        result.geometry = source.geometry; result.layout_mode = mode(source);
        result.version = source.state->links.empty() && source.next_link == 1 ? 5u : 6u;
        result.next_link = source.next_link;
        for (const auto& entry : source.state->links) {
            const auto owner = next_capture.owners.find(entry.first);
            if (owner == next_capture.owners.end()) throw std::logic_error("portable Link has no actual Text owner");
            auto& links = result.links[owner->second];
            links.reserve(entry.second.links.size());
            for (const auto& link : entry.second.links)
                links.push_back({link.info.id, link.info.event, link.info.characters,
                    link.info.enabled, link.info.hovered, link.square, link.colors});
        }
        if (result.layout_mode == PortableTextLayoutMode::selector) {
            if (!fonts) throw std::logic_error("portable selector capture requires its actual rasterizer configuration");
            result.font_archive = fonts->portable_archive_identity();
        }
        result.stack = source.state->stack; result.fonts = source.state->fonts().export_portable_state();
        result.layered = source.state->layered.read(); result.tween_configuration = source.state->tweens.read();
        for (const auto& item : source.state->pages) result.pages.emplace(item.first, page(item.second));
        for (const auto& item : source.state->retained_layouts) {
            const auto owner = next_capture.owners.find(item.first);
            // Collected owners leave optional non-owning preparation bookkeeping.
            // Their identity cannot be referenced or drawn by the actual timeline.
            if (owner != next_capture.owners.end())
                result.retained_layouts.emplace(owner->second, PortableRetainedTextLayout{page(item.second.page), item.second.font});
        }
        for (const auto& item : source.state->outgoing_layouts) {
            const auto owner = next_capture.owners.find(item.first);
            if (owner != next_capture.owners.end())
                result.outgoing_layouts.emplace(owner->second, PortableRetainedTextLayout{page(item.second.page), item.second.font});
        }
        for (const auto& item : source.state->backends.read()) {
            if (!fonts) throw std::logic_error("portable resource-font capture requires its actual rasterizer owner");
            result.backends.emplace(item.first, fonts->export_portable_selection(item.second, result.font_archive));
        }
        (void)portable_text_payload_bytes(result, images.bindings(), limits);
        images_rollback.commit();
        if (captured) captured->owners.swap(next_capture.owners);
        return result;
    }
    static PreparedPortableText prepare(const PortableTextState& state, const PortableImageBindings& images,
            PortableTextEnvironment environment, TextLayersLimits limits) {
        (void)portable_text_payload_bytes(state, images, limits);
        auto result = std::make_unique<TextLayers>(std::move(environment.provider), limits,
            std::move(environment.font_resolver), state.geometry, std::move(environment.font_selector),
            std::move(environment.properties), std::move(environment.fresh_font));
        if (mode(*result->impl_) != state.layout_mode)
            throw std::invalid_argument("portable text layout environment differs from the captured owner");
        if (state.layout_mode == PortableTextLayoutMode::selector) {
            if (!environment.fonts) throw std::logic_error("portable selector import requires an isolated rasterizer configuration");
            const auto identity = environment.fonts->portable_archive_identity();
            if (identity.backend_identity != state.font_archive.backend_identity || identity.face_index != state.font_archive.face_index)
                throw std::invalid_argument("portable text font configuration differs from the captured owner");
        }
        auto next = std::make_shared<SelectionState>(result->impl_->fresh_font);
        next->stack = state.stack; next->edit_fonts().import_portable_state(state.fonts);
        next->layered.edit() = state.layered; next->tweens.edit() = state.tween_configuration;
        // Portable Text has no bank-presence bits; empty banks restore as absent.
        for (const auto& item : state.tween_configuration) {
            auto& presence = next->tween_presence.edit()[item.first];
            for (std::size_t i = 0; i < presence.size(); ++i) presence[i] = !item.second[i].empty();
        }
        for (const auto& item : state.pages) next->pages.emplace(item.first, page(item.second));
        for (const auto& item : state.backends) {
            if (!environment.fonts) throw std::logic_error("portable resource-font import requires an isolated rasterizer owner");
            next->backends.edit().emplace(item.first, environment.fonts->import_portable_selection(item.second, state.font_archive));
        }
        auto owners = result->impl_->text.import_portable_state(state.text, images, state.version);
        for (const auto& item : state.retained_layouts)
            next->retained_layouts.emplace(owners.at(item.first), RetainedTextLayout{page(item.second.page), item.second.font});
        for (const auto& item : state.outgoing_layouts)
            next->outgoing_layouts.emplace(owners.at(item.first), OutgoingTextLayout{page(item.second.page), item.second.font, {}});
        for (const auto& entry : state.links) {
            auto& page = next->links[owners.at(entry.first)];
            page.links.reserve(entry.second.size());
            for (const auto& value : entry.second) {
                LinkState link;
                link.info = {value.id, value.event, value.characters, value.enabled, value.hovered, value.square};
                link.square = value.square; link.colors = value.colors;
                page.links.push_back(std::move(link));
            }
        }
        link_budget(*next, limits);
        outgoing_budget(*next, result->impl_->text.stats().payload_bytes, limits);
        result->impl_->next_link = state.next_link;
        result->impl_->state = std::move(next);
        return {std::move(result), std::move(owners)};
    }
};
PortableTextState export_portable_text_state(const TextLayers& text, PortableImageCapture& images,
        const FreeTypeFont* fonts, PortableTextCaptureBindings* captured, TextLayersLimits limits) {
    return PortableTextAccess::capture(text, images, fonts, captured, limits);
}
PreparedPortableText prepare_portable_text_layers(const PortableTextState& state,
        const PortableImageBindings& images, PortableTextEnvironment environment, TextLayersLimits limits) {
    return PortableTextAccess::prepare(state, images, std::move(environment), limits);
}

namespace {
std::shared_ptr<const RgbaImage> materialized_image(std::optional<RgbaImage> image, ImageLimits) {
    return seal_immutable_rgba(std::make_shared<const RgbaImage>(std::move(*image)));
}
std::shared_ptr<const RgbaImage> materialized_image(std::shared_ptr<const RgbaImage> image, ImageLimits limits) {
    if (!limits.max_file_bytes || !limits.max_dimension || !limits.max_rgba_bytes || !limits.max_chunks)
        throw ImageLoadError(ImageLoadErrorCode::invalid_request, ImageLoadStage::request, "",
                             "image limits must be positive");
    if (!image->width || !image->height || image->width > limits.max_dimension || image->height > limits.max_dimension)
        throw ImageLoadError(ImageLoadErrorCode::decoder_failure, ImageLoadStage::decode, "",
                             "shared image dimensions are inconsistent");
    const auto width = static_cast<std::size_t>(image->width);
    if (width > std::numeric_limits<std::size_t>::max() / image->height
        || width * image->height > std::numeric_limits<std::size_t>::max() / 4)
        throw ImageLoadError(ImageLoadErrorCode::budget_exceeded, ImageLoadStage::decode, "",
                             "shared image size overflow");
    const auto bytes = width * image->height * 4;
    if (bytes > limits.max_rgba_bytes || image->pixels.capacity() > limits.max_rgba_bytes)
        throw ImageLoadError(ImageLoadErrorCode::budget_exceeded, ImageLoadStage::decode, "",
                             "shared image exceeds RGBA byte budget");
    if (image->pixels.size() != bytes)
        throw ImageLoadError(ImageLoadErrorCode::decoder_failure, ImageLoadStage::decode, "",
                             "shared image has inconsistent pixel storage");
    return image;
}
template<class ImageReader>
PreparedLyc materialize_lyc(const ScriptTag& tag, ImageReader reader,
                          ImageLimits limits, bool hierarchy, bool debug_skip) {
    (void)validate_tag(tag);
    if (tag.name != "lyc") throw std::invalid_argument("layer materializer requires lyc");
    // The Rev3294 creation path carries ordinary properties without invoking
    // SetProperty. Keep birth visibility and the full source image; the
    // wrapper's later lyprop consumes visibility, source clip and draw mode.
    fields(tag, {"id", "file", "width", "height", "color", "x", "y", "xscale", "yscale", "anchorx", "anchory", "alpha", "visible", "clip", "layermode", "draggable", "dragarea", "clickablethreshold"});
    PreparedLyc result;
    result.name = required(tag, "id");
    if (hierarchy) {
        const auto path = LayerPath::parse(result.name);
        result.numeric_id = path.components().back().number;
        result.node.properties.sibling_name = path.components().back().identifier;
        result.node.properties.sibling_kind = path.components().back().kind;
    } else result.numeric_id = signed_name(result.name);
    result.node.properties.z = result.numeric_id;
    if (debug_skip) return result;
    const auto file = tag.parameters.find("file");
    if (file != tag.parameters.end() && !file->second.empty()) {
        no_nul(file->second, "lyc file");
        if (!reader) throw std::logic_error("lyc image requires an actual image reader");
        const bool can_fill = tag.parameters.count("width") && tag.parameters.count("height")
            && tag.parameters.count("color");
        std::invoke_result_t<ImageReader&, std::string_view> decoded;
        try { decoded = reader(file->second); }
        catch (const ImageLoadError& error) {
            if (!can_fill || error.stage() != ImageLoadStage::decode
                || (error.code() != ImageLoadErrorCode::malformed_image
                    && error.code() != ImageLoadErrorCode::unsupported_image)) throw;
        }
        if (decoded) {
            auto image = materialized_image(std::move(decoded), limits);
            result.node.kind = SceneNodeKind::image;
            result.node.bounds = {0, 0, double(image->width), double(image->height)};
            result.anchor = {double(image->width) / 2, double(image->height) / 2};
            result.node.surface_format = image->opaque_gray8_source ? 0u : 2u;
            result.node.image = std::move(image);
            return result;
        }
        if (command_log_and_return && !can_fill)
            throw std::invalid_argument("lyc image resource was not found: " + file->second);
    }
    const auto width = dimension(required(tag, "width"), limits);
    const auto height = dimension(required(tag, "height"), limits);
    const auto pixels = std::uint64_t(width) * height;
    if (pixels > limits.max_rgba_bytes / 4)
        throw std::length_error("lyc filled surface exceeds RGBA byte budget");
    // CommandLyc fills a source Surface before publishing its layer. Keep its
    // physical color separate from later ColorMultiply/negative/grayscale.
    const auto color = surface_color(required(tag, "color"));
    RgbaImage image;
    image.width = width;
    image.height = height;
    image.pixels.resize(static_cast<std::size_t>(pixels) * 4);
    if (image.pixels.capacity() > limits.max_rgba_bytes)
        throw std::length_error("lyc filled surface allocation exceeds RGBA byte budget");
    for (std::size_t offset = 0; offset < image.pixels.size(); offset += 4)
        std::copy(color.begin(), color.end(), image.pixels.begin() + offset);
    result.node.kind = SceneNodeKind::image;
    result.node.bounds = {0, 0, double(width), double(height)};
    result.node.surface_format = 2;
    result.node.image = seal_immutable_rgba(std::make_shared<const RgbaImage>(std::move(image)));
    result.anchor = {double(width) / 2, double(height) / 2};
    result.filled_surface = true;
    return result;
}
} // namespace
PreparedLyc prepare_lyc(const ScriptTag& tag, PngReader reader, ImageLimits limits) {
    DecodedImageReader decoded;
    if (reader) decoded = [reader = std::move(reader), limits](std::string_view path) -> std::optional<RgbaImage> {
        const auto bytes = reader(path);
        if (!bytes) return std::nullopt;
        return decode_png_rgba(*bytes, limits);
    };
    return materialize_lyc(tag, std::move(decoded), limits, false, false);
}
PreparedLyc prepare_lyc_image(const ScriptTag& tag, DecodedImageReader reader, ImageLimits limits, bool debug_skip) {
    return materialize_lyc(tag, std::move(reader), limits, true, debug_skip);
}
PreparedLyc prepare_lyc_shared_image(const ScriptTag& tag, SharedImageReader reader, ImageLimits limits, bool debug_skip) {
    return materialize_lyc(tag, std::move(reader), limits, true, debug_skip);
}
} // namespace selenis
