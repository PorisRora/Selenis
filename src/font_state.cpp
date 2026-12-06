// SPDX-License-Identifier: GPL-3.0-or-later
#include "decimal_chars.hpp"
#include "selenis/command_policy.hpp"
#include "selenis/font_state.hpp"
#include "selenis/portable_font.hpp"
#include <algorithm>
#include <charconv>
#include <cfenv>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
void message_name(std::string_view value) {
    if (value.size() > FontState::maximum_message_bytes)
        throw std::length_error("font state message name exceeds 256 bytes");
    if (value.find('\0') != value.npos)
        throw std::invalid_argument("font state message name contains NUL");
}
void fields(const ScriptTag& tag, std::initializer_list<std::string_view> supported) {
    // The reviewed Rev3294 fontdefault calls only CFontProperty's table
    // consumer; stack belongs to CommandFont, not the default-property owner.
    // Limit this admission to the selector observed on the startup path.
    const auto default_entry_field = [&](const auto& field) {
        return tag.name == "fontdefault" && field.first == "stack" && field.second == "0";
    };
    // Only font admits these framework orchestration keys. Their consumers
    // live elsewhere; none of them becomes a stored FontStyle property.
    const auto font_entry_field = [&](std::string_view key) {
        return tag.name == "font" && (key == "stack" || key == "layered" || key == "show"
            || key == "indent" || key == "prohibit" || key == "wordparts"
            || key == "logicalrange" || key == "range" || key == "nest");
    };
    for (const auto& field : tag.parameters)
        if (std::find(supported.begin(), supported.end(), field.first) == supported.end()
            && !font_entry_field(field.first)
            && !default_entry_field(field)
            && !event_routing_field(tag, field.first))
            { if (!command_log_and_return) throw std::invalid_argument("unsupported " + tag.name + " field: " + field.first); }
}
unsigned decimal(std::string_view value) {
    if (value.empty()) throw std::invalid_argument("font integer requires decimal digits");
    for (const auto byte : value)
        if (byte < '0' || byte > '9')
            throw std::invalid_argument("font integer requires decimal digits");
    unsigned result = 0;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size())
        throw std::invalid_argument("font integer is out of range");
    return result;
}
unsigned bounded_decimal(std::string_view value, unsigned minimum, unsigned maximum) {
    const auto result = decimal(value);
    if (result < minimum || result > maximum)
        throw std::invalid_argument("font integer exceeds the supported property range");
    return result;
}
int signed_decimal(std::string_view value, unsigned maximum) {
    const bool negative = !value.empty() && value.front() == '-';
    if (negative) value.remove_prefix(1);
    const auto magnitude = bounded_decimal(value, 0, maximum);
    return negative ? -static_cast<int>(magnitude) : static_cast<int>(magnitude);
}
float ordinary_number(std::string_view value, double minimum, double maximum, float divisor = 1) {
    double number = 0;
    const auto parsed = parse_decimal_chars(value.data(), value.data() + value.size(), number);
    if (value.empty() || parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size()
        || !std::isfinite(number) || number < minimum || number > maximum
        || std::fegetround() != FE_TONEAREST)
        throw std::invalid_argument("font character property exceeds finite ordinary bounds");
    volatile float normalized = static_cast<float>(number) / divisor;
    return normalized;
}
std::uint32_t color_word(std::string_view value) {
    if (value.size() >= 2 && value[0] == '0' && (value[1] == 'x' || value[1] == 'X'))
        value.remove_prefix(2);
    if (value.empty() || value.size() > 8)
        throw std::invalid_argument("font color requires 1..8 hexadecimal digits");
    for (const auto byte : value)
        if (!((byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f')
              || (byte >= 'A' && byte <= 'F')))
            throw std::invalid_argument("font color requires hexadecimal digits");
    std::uint32_t result = 0;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size())
        throw std::invalid_argument("font color word is out of range");
    return result;
}
void style_tokens(FontStyle& style, std::string_view value) {
    style.flags = 0;
    if (value == "normal") return;
    bool decoration = false, shadow = false, outline = false;
    while (!value.empty()) {
        const auto comma = value.find(',');
        const auto token = value.substr(0, comma);
        unsigned bit = 0;
        if (token == "bold") bit = 1;
        else if (token == "italic") bit = 2;
        else if (token == "single") decoration = true;
        else if (token == "shadow") { decoration = true; shadow = true; }
        else if (token == "outline") { decoration = true; outline = true; }
        else if (token == "outline_shadow") { decoration = true; shadow = outline = true; }
        else throw std::invalid_argument("unsupported or malformed font style token");
        if (style.flags & bit) throw std::invalid_argument("duplicate font style token");
        style.flags |= bit;
        if (comma == value.npos) {
            if (decoration) {
                style.shadow = style.ruby_shadow = shadow ? 1 : 0;
                style.outline = style.ruby_outline = outline ? 1 : 0;
            }
            return;
        }
        value.remove_prefix(comma + 1);
    }
    throw std::invalid_argument("font style requires nonempty tokens");
}
void update_style(FontStyle& style, const ScriptTag& tag) {
    for (const auto& field : tag.parameters) {
        const auto& key = field.first;
        const auto& value = field.second;
        if (key == "face" || key == "rubyface") {
            if (value.size() > FontState::maximum_face_bytes)
                throw std::length_error("font face exceeds 1024 bytes");
            if (value.find('\0') != value.npos)
                throw std::invalid_argument("font face contains NUL");
            if (key == "face") style.face = value;
            else style.ruby_face = value;
        } else if (key == "size" || key == "rubysize") {
            const auto size = bounded_decimal(value, key == "size" ? 1u : 0u, FontState::maximum_size);
            if (key == "size") style.size = size;
            else style.layout.ruby_size = size;
        } else if (key == "shadow" || key == "outline" || key == "rubyshadow" || key == "rubyoutline") {
            const auto distance = bounded_decimal(value, 0, 64);
            if (key == "shadow") style.shadow = distance;
            else if (key == "outline") style.outline = distance;
            else if (key == "rubyshadow") style.ruby_shadow = distance;
            else style.ruby_outline = distance;
        } else if (key == "left" || key == "top") {
            const auto position = signed_decimal(value, 1000000);
            if (key == "left") style.layout.left = position;
            else style.layout.top = position;
        } else if (key == "width" || key == "height") {
            const auto extent = static_cast<int>(bounded_decimal(value, 1, 1000000));
            if (key == "width") style.layout.width = extent;
            else style.layout.height = extent;
        } else if (key == "spacetop" || key == "spacemiddle" || key == "spacebottom") {
            const auto spacing = signed_decimal(value, 100000);
            if (key == "spacetop") style.layout.space_top = spacing;
            else if (key == "spacemiddle") style.layout.space_middle = spacing;
            else style.layout.space_bottom = spacing;
        } else if (key == "kerning" || key == "rubykerning") {
            const auto spacing = signed_decimal(value, 512);
            if (key == "kerning") style.layout.kerning = spacing;
            else style.layout.ruby_kerning = spacing;
        } else if (key == "alpha") style.alpha = ordinary_number(value, 0, 255, 255);
        else if (key == "rotate") style.rotate = ordinary_number(value, -1000000, 1000000);
        else if (key == "xscale" || key == "yscale") {
            const auto scale = ordinary_number(value, -1000000, 1000000, 100);
            if (key == "xscale") style.xscale = scale; else style.yscale = scale;
        } else if (key == "hung" || key == "overflow" || key == "vertical") {
            if (value != "0" && value != "1")
                throw std::invalid_argument("font hung/overflow/vertical requires supported canonical 0 or 1");
            if (key == "hung") style.hung = value == "1";
            else if (key == "vertical") style.vertical = value == "1";
            else style.overflow = value == "1" ? 1u : 0u;
        } else if (key == "align") {
            if (value != "left" && value != "center" && value != "right" && value != "equalize")
                throw std::invalid_argument("unsupported or malformed font alignment");
            style.layout.align = value;
        } else if (key == "color") style.color = color_word(value);
        else if (key == "shadowcolor") style.shadow_color = color_word(value);
        else if (key == "outlinecolor") style.outline_color = color_word(value);
        else if (key == "stack" && value.find('\0') != value.npos)
            throw std::invalid_argument("font stack selector contains NUL");
    }
    // Rev3294 applies numeric decorations first, then clears the style mask and
    // merges decoration tokens, independently of parameter-map ordering.
    const auto tokens = tag.parameters.find("style");
    if (tokens != tag.parameters.end()) style_tokens(style, tokens->second);
}
const FontStack& empty_stack() {
    static const FontStack empty;
    return empty;
}
std::size_t style_bytes(const FontStyle& style) noexcept {
    return sizeof(FontStyle) + style.face.size() + style.ruby_face.size()
        + (style.layout.align ? style.layout.align->size() : 0);
}
bool default_stack(const FontStack& stack, const FontStyle& fresh) noexcept {
    return stack.size() == 1 && stack.front() == fresh;
}
} // namespace

bool FontLayoutProperties::operator==(const FontLayoutProperties& other) const noexcept {
    return left == other.left && top == other.top && width == other.width && height == other.height
        && ruby_size == other.ruby_size && space_top == other.space_top
        && space_middle == other.space_middle && space_bottom == other.space_bottom
        && kerning == other.kerning && ruby_kerning == other.ruby_kerning && align == other.align;
}
bool FontStyle::operator==(const FontStyle& other) const noexcept {
    return face == other.face && size == other.size && shadow == other.shadow
        && outline == other.outline && ruby_shadow == other.ruby_shadow
        && ruby_outline == other.ruby_outline && ruby_face == other.ruby_face
        && layout == other.layout && color == other.color
        && shadow_color == other.shadow_color && outline_color == other.outline_color
        && flags == other.flags && hung == other.hung && overflow == other.overflow
        && alpha == other.alpha && rotate == other.rotate && xscale == other.xscale
        && yscale == other.yscale && vertical == other.vertical;
}
ScriptTag font_style_tag(const FontStyle& style, bool replace_top) {
    validate_font_style(style);
    ScriptTag result{"font", {}, {}, 0};
    auto& p = result.parameters;
    p["stack"] = replace_top ? "0" : "1";
    p["face"] = style.face; p["rubyface"] = style.ruby_face;
    p["size"] = std::to_string(style.size); p["shadow"] = std::to_string(style.shadow);
    p["outline"] = std::to_string(style.outline); p["rubyshadow"] = std::to_string(style.ruby_shadow);
    p["rubyoutline"] = std::to_string(style.ruby_outline);
    p["hung"] = style.hung ? "1" : "0"; p["overflow"] = std::to_string(style.overflow);
    p["vertical"] = style.vertical ? "1" : "0";
    const auto number = [](double value) {
        char output[64];
        const auto formatted = std::to_chars(output, output + sizeof(output), value,
            std::chars_format::general, std::numeric_limits<double>::max_digits10);
        if (formatted.ec != std::errc{}) throw std::invalid_argument("font number formatting failed");
        return std::string(output, formatted.ptr);
    };
    p["alpha"] = number(double(style.alpha) * 255); p["rotate"] = number(style.rotate);
    p["xscale"] = number(double(style.xscale) * 100); p["yscale"] = number(double(style.yscale) * 100);
    const auto hex = [](std::uint32_t value) {
        char output[8]; const auto formatted = std::to_chars(output, output + sizeof(output), value, 16);
        if (formatted.ec != std::errc{}) throw std::invalid_argument("font color formatting failed");
        for (char* at = output; at != formatted.ptr; ++at)
            if (*at >= 'a' && *at <= 'f') *at -= 'a' - 'A';
        return "0x" + std::string(output, formatted.ptr);
    };
    p["color"] = hex(style.color); p["shadowcolor"] = hex(style.shadow_color);
    p["outlinecolor"] = hex(style.outline_color);
    p["style"] = style.flags == 3 ? "bold,italic" : style.flags == 1 ? "bold"
        : style.flags == 2 ? "italic" : "normal";
    const auto present = [&p](const char* key, const auto& value) {
        if (value) p[key] = std::to_string(*value);
    };
    present("left", style.layout.left); present("top", style.layout.top);
    present("width", style.layout.width); present("height", style.layout.height);
    present("rubysize", style.layout.ruby_size); present("spacetop", style.layout.space_top);
    present("spacemiddle", style.layout.space_middle); present("spacebottom", style.layout.space_bottom);
    p["kerning"] = std::to_string(style.layout.kerning); p["rubykerning"] = std::to_string(style.layout.ruby_kerning);
    if (style.layout.align) p["align"] = *style.layout.align;
    return result;
}
FontState::FontState() : FontState(FontStyle{}) {}
FontState::FontState(FontStyle fresh) : fresh_(std::move(fresh)), defaults_(fresh_) {
    validate_font_style(fresh_);
}
FontState& FontState::operator=(const FontState& other) {
    if (this != &other) {
        FontState next(other);
        swap(next);
    }
    return *this;
}
void FontState::swap(FontState& other) noexcept {
    using std::swap;
    swap(fresh_, other.fresh_);
    swap(defaults_, other.defaults_);
    messages_.swap(other.messages_);
}
bool FontState::handles(std::string_view command) const noexcept {
    return command == "font" || command == "/font" || command == "fontinit"
        || command == "fontdefault";
}
const FontStyle& FontState::current(std::string_view message) const {
    message_name(message);
    const auto found = messages_.find(message);
    return found == messages_.end() || found->second.active.empty()
        ? defaults_ : found->second.active.back();
}
const FontStack& FontState::stack(std::string_view message) const {
    message_name(message);
    const auto found = messages_.find(message);
    return found == messages_.end() ? empty_stack() : found->second.active;
}
const FontStack& FontState::page_start(std::string_view message) const {
    message_name(message);
    const auto found = messages_.find(message);
    return found == messages_.end() ? empty_stack() : found->second.page_start;
}
std::size_t FontState::stack_bytes(const Message& message) noexcept {
    std::size_t result=0;
    for (const auto& style:message.active) result+=style_bytes(style);
    for (const auto& style:message.page_start) result+=style_bytes(style);
    return result;
}
// All other messages belong to the already-admitted bank. The replacement
// is private until both its depth and the complete resulting byte count fit.
void FontState::replace_message(std::string_view name,Message replacement) {
    const auto found=messages_.find(name);
    if (found==messages_.end() && messages_.size()>=maximum_messages)
        throw std::length_error("font state message count exceeds its budget");
    if (replacement.active.size()>maximum_stack || replacement.page_start.size()>maximum_stack)
        throw std::length_error("font state stack depth exceeds 256");
    auto retained=byte_count();
    auto added=stack_bytes(replacement);
    if (found!=messages_.end()) retained-=stack_bytes(found->second);
    else added+=sizeof(std::string)+name.size()+sizeof(Message);
    if (retained>maximum_bytes || added>maximum_bytes-retained)
        throw std::length_error("font state aggregate payload exceeds 4 MiB");
    if (found==messages_.end()) messages_.emplace(std::string(name),std::move(replacement));
    else found->second=std::move(replacement);
}
std::size_t FontState::byte_count() const noexcept {
    auto bytes = style_bytes(defaults_);
    for (const auto& entry : messages_) {
        bytes += sizeof(std::string) + entry.first.size() + sizeof(Message);
        bytes+=stack_bytes(entry.second);
    }
    return bytes;
}
void FontState::check_budget() const {
    if (messages_.size() > maximum_messages)
        throw std::length_error("font state message count exceeds its budget");
    for (const auto& entry : messages_)
        if (entry.second.active.size() > maximum_stack
            || entry.second.page_start.size() > maximum_stack)
            throw std::length_error("font state stack depth exceeds 256");
    if (byte_count() > maximum_bytes)
        throw std::length_error("font state aggregate payload exceeds 4 MiB");
}
void FontState::ensure_message(std::string_view message) {
    message_name(message);
    if (messages_.find(message) != messages_.end()) return;
    if (messages_.size() == maximum_messages)
        throw std::length_error("font state message count exceeds its budget");
    replace_message(message,Message{{defaults_},{defaults_}});
}
void FontState::start_page(std::string_view message) {
    message_name(message);
    const auto found = messages_.find(message);
    if (found == messages_.end()) {
        ensure_message(message);
        return;
    }
    replace_message(message,Message{found->second.active,found->second.active});
}
void FontState::restore_page_fonts(std::string_view message, const FontStack& fonts) {
    message_name(message);
    if (fonts.size() > maximum_stack) throw std::length_error("history font stack exceeds 256 entries");
    for (const auto& style : fonts) validate_font_style(style);
    FontState next(*this);
    const FontStack seed = fonts.empty() ? FontStack{next.defaults_} : fonts;
    next.messages_.insert_or_assign(std::string(message), Message{seed, seed});
    next.check_budget(); swap(next);
}
void FontState::apply(const ScriptTag& tag, std::string_view message) {
    validate_tag(tag);
    if (!handles(tag.name)) throw std::invalid_argument("unsupported font state command: " + tag.name);
    if (tag.name == "font" || tag.name == "fontdefault")
        fields(tag, {"face", "rubyface", "size", "rubysize", "shadow", "outline", "rubyshadow", "rubyoutline",
            "color", "shadowcolor", "outlinecolor", "style", "left", "top", "width", "height",
            "spacetop", "spacemiddle", "spacebottom", "kerning", "rubykerning", "align", "hung", "overflow",
            "alpha", "rotate", "xscale", "yscale", "vertical"});
    else fields(tag, {});

    if (tag.name == "fontdefault") {
        auto style = defaults_;
        update_style(style, tag);
        FontState next(*this);
        next.defaults_ = std::move(style);
        next.check_budget();
        swap(next);
        return;
    }
    message_name(message);
    const auto found = messages_.find(message);
    if (tag.name == "/font") {
        if (found == messages_.end() || found->second.active.size() <= 1)
            throw std::logic_error("font close cannot remove the stack floor");
        found->second.active.pop_back();
        return;
    }
    if (found == messages_.end() && messages_.size() == maximum_messages)
        throw std::length_error("font state message count exceeds its budget");
    auto style = tag.name == "fontinit" ? defaults_ : current(message);
    if (tag.name == "font") update_style(style, tag);
    auto replacement=found==messages_.end() ? Message{{},{defaults_}} : found->second;
    auto& active=replacement.active;
    if (tag.name == "fontinit") active = {std::move(style)};
    else {
        const auto selector = tag.parameters.find("stack");
        if (!active.empty() && selector != tag.parameters.end() && selector->second == "0")
            active.back() = std::move(style);
        else {
            if (active.size() == maximum_stack)
                throw std::length_error("font state stack depth exceeds 256");
            active.push_back(std::move(style));
        }
    }
    replace_message(message,std::move(replacement));
}
bool FontState::has_nondefault_state() const noexcept {
    if (defaults_ != fresh_) return true;
    for (const auto& entry : messages_)
        if (!default_stack(entry.second.active, fresh_) || !default_stack(entry.second.page_start, fresh_))
            return true;
    return false;
}
PortableFontState FontState::export_portable_state() const {
    PortableFontState result; result.defaults = defaults_;
    for (const auto& item : messages_)
        result.messages.emplace(item.first, PortableFontStacks{item.second.active, item.second.page_start});
    (void)portable_font_state_bytes(result);
    return result;
}
void FontState::clone_message(std::string_view source, std::string_view destination, bool copy) {
    if (!messages_.count(source) || messages_.count(destination))
        throw std::invalid_argument("font clone requires an existing source and fresh destination");
    // A true Text assignment retains actual source font properties; the native
    // false constructor does not retain its source font/provider defaults.
    FontState next(*this);
    const auto initial = copy ? messages_.find(source)->second : Message{{fresh_}, {fresh_}};
    next.messages_.emplace(std::string(destination), initial);
    next.check_budget(); swap(next);
}
void FontState::import_portable_state(const PortableFontState& state) {
    (void)portable_font_state_bytes(state);
    FontState next(fresh_); next.defaults_ = state.defaults;
    for (const auto& item : state.messages)
        next.messages_.emplace(item.first, Message{item.second.active, item.second.page_start});
    next.check_budget(); swap(next);
}
} // namespace selenis
