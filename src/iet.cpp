// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/iet.hpp"
#include "selenis/capacity_defaults.hpp"
#include "selenis/ini.hpp"
#include <tao/pegtl.hpp>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
namespace peg = tao::pegtl;
constexpr std::size_t maximum_file_bytes = 8 * 1024 * 1024;
constexpr auto maximum_records = capacity::blocks;
constexpr std::size_t maximum_decoded_bytes = 16 * 1024 * 1024;
constexpr std::size_t maximum_identifier_bytes = 128;
constexpr std::size_t maximum_value_bytes = 16 * 1024;
constexpr std::size_t maximum_attributes = 128;
constexpr std::size_t maximum_tag_bytes = 64 * 1024;

namespace grammar {
struct horizontal : peg::one<' ', '\t'> {};
struct spaces : peg::star<horizontal> {};
struct newline : peg::sor<peg::string<'\r', '\n'>, peg::one<'\n'>> {};
struct tag_separator : peg::sor<horizontal, newline> {};
struct tag_spaces : peg::star<tag_separator> {};
struct non_ascii : peg::utf8::range<0x80, 0x10ffff> {};
struct literal_character : peg::sor<peg::range<0x20, 0x7e>, peg::one<'\t'>, non_ascii> {};
struct encoding : peg::must<peg::star<peg::sor<literal_character, newline>>, peg::eof> {};
struct identifier : peg::seq<peg::sor<peg::ascii::alpha, peg::one<'_'>, non_ascii>,
                             peg::star<peg::sor<peg::ascii::alnum, peg::one<'_'>, non_ascii>>> {};
struct record_end : peg::sor<newline, peg::eof> {};
struct tag_start : peg::one<'['> {};
struct tag_name : peg::seq<peg::opt<peg::one<'/'>>, identifier> {};
struct field_key : identifier {};
struct escape : peg::if_must<peg::one<'\\'>, literal_character> {};
struct quoted_plain : peg::seq<peg::not_at<peg::one<'"', '\\'>>, literal_character> {};
struct quoted_body : peg::star<peg::sor<escape, quoted_plain>> {};
struct quoted_value : peg::if_must<peg::one<'"'>, quoted_body, peg::one<'"'>> {};
struct bare_character : peg::sor<peg::ascii::alnum, peg::one<'_', '.', '/', ':', '+', '-', '$', ','>, non_ascii> {};
struct bare_value : peg::plus<peg::seq<peg::not_at<peg::string<'/', '/'>>, bare_character>> {};
struct value : peg::sor<quoted_value, bare_value> {};
struct parameter : peg::seq<peg::at<peg::seq<identifier, tag_spaces, peg::one<'='>>>,
                            field_key, tag_spaces, peg::must<peg::one<'='>, tag_spaces, value>> {};
struct positional_value : bare_value {};
struct field : peg::sor<parameter, positional_value> {};
// A comma after a quoted value is another token, not discarded punctuation.
struct adjacent_comma_field : peg::seq<peg::at<peg::one<','>>, peg::must<positional_value>> {};
struct separated_parameter : peg::seq<peg::plus<tag_separator>, peg::not_at<peg::one<']'>>,
                                      peg::must<field>, peg::star<adjacent_comma_field>> {};
struct tag : peg::if_must<tag_start, spaces, tag_name, peg::star<separated_parameter>,
                          tag_spaces, peg::one<']'>> {};
struct lua_open : peg::seq<peg::one<'['>, spaces, peg::string<'l', 'u', 'a'>, spaces, peg::one<']'>> {};
struct lua_close : peg::string<'[', '/', 'l', 'u', 'a', ']'> {};
// Project policy: the first raw sentinel closes even inside Lua strings/comments.
struct lua_body : peg::until<peg::at<lua_close>> {};
struct lua_tag : peg::if_must<lua_open, lua_body, lua_close> {};
struct tag_or_lua : peg::sor<lua_tag, tag> {};
struct label_name : identifier {};
struct label : peg::if_must<peg::one<'*'>, label_name, spaces, record_end> {};
struct mark_start : peg::one<'@'> {};
struct mark : peg::if_must<mark_start, spaces, record_end> {};
struct text_start : peg::one<'\\'> {};
struct text_plain : peg::seq<peg::not_at<peg::one<'[', '@', ';', '\\'>>,
                             peg::not_at<peg::string<'/', '/'>>,
                             peg::not_at<peg::string<'/', '*'>>, literal_character> {};
struct text_payload : peg::seq<peg::sor<peg::range<0x21, 0x7e>, non_ascii>,
                               peg::star<peg::sor<escape, text_plain>>> {};
struct text : peg::if_must<text_start, text_payload, record_end> {};
struct plain_text_start : peg::seq<peg::at<peg::one<'-'>>> {};
struct plain_text_payload : peg::seq<peg::one<'-'>, peg::star<peg::sor<escape, text_plain>>> {};
struct plain_text : peg::if_must<plain_text_start, plain_text_payload, record_end> {};
struct line_comment : peg::seq<peg::sor<peg::one<';'>, peg::string<'/', '/'>>,
                               peg::star<literal_character>, record_end> {};
struct tag_sequence : peg::seq<tag_or_lua,
    peg::star<peg::seq<spaces, peg::at<peg::one<'['>>, tag_or_lua>>,
    spaces, peg::sor<line_comment, record_end>> {};
struct comment_open : peg::string<'/', '*'> {};
struct comment_close : peg::string<'*', '/'> {};
struct comment_character : peg::seq<peg::not_at<comment_close>,
                                    peg::sor<literal_character, newline>> {};
struct block_comment : peg::if_must<comment_open, peg::star<comment_character>,
                                    comment_close, spaces, record_end> {};
struct physical_record : peg::seq<spaces,
    peg::sor<tag_sequence, label, mark, text, plain_text, line_comment, block_comment, newline>> {};
struct complete : peg::must<peg::opt<peg::utf8::bom>,
                            peg::star<physical_record>, spaces, peg::eof> {};
}

std::string context(const peg::position& position) {
    return "IET " + position.source + " at byte " + std::to_string(position.byte)
        + " (line " + std::to_string(position.line) + ", column "
        + std::to_string(position.column) + "): ";
}
[[noreturn]] void invalid(const peg::position& position, const char* message) {
    throw std::invalid_argument(context(position) + message);
}
[[noreturn]] void limit(const peg::position& position, const char* message) {
    throw std::length_error(context(position) + message);
}

// Match the ordinary resource-key policy without linking a resource provider.
std::string source_name(std::string_view source, bool ascii_only = true) {
    if (source.empty() || source.size() > 1024)
        throw std::invalid_argument("IET source key must be 1..1024 bytes");
    std::string result;
    result.reserve(source.size());
    for (const unsigned char byte : source) {
        if (byte < 0x20 || byte == 0x7f || (ascii_only && byte > 0x7e) || byte == ':')
            throw std::invalid_argument("IET source key must be printable ASCII without alias/drive syntax");
        result.push_back(byte == '\\' ? '/' : static_cast<char>(byte));
    }
    std::size_t begin = 0;
    for (;;) {
        const auto end = result.find('/', begin);
        const auto part = std::string_view(result).substr(begin, end == result.npos ? end : end - begin);
        if (part.empty() || part == "." || part == "..")
            throw std::invalid_argument("IET source key requires relative nonempty nondot components");
        if (end == result.npos) return result;
        begin = end + 1;
    }
}

struct Decoding {
    struct ConditionalLayer {
        std::size_t condition;
        std::vector<std::size_t> exits;
        bool has_else;
        peg::position opened;
    };
    IetDocument document;
    ScriptTag pending;
    std::string key;
    std::size_t offset = 0, block_bytes = 0, decoded_bytes = 0;
    std::size_t positional_index = 0;
    std::vector<ConditionalLayer> conditionals;

    void record_budget(const peg::position& position) const {
        if (document.blocks.size() + document.labels.size() >= maximum_records)
            limit(position, "blocks plus labels exceed the script record budget");
    }
    void label_budget(const peg::position& position) const {
        record_budget(position);
        if (document.labels.size() >= capacity::labels)
            limit(position, "labels exceed the script label budget");
    }
    void begin(const peg::position& position, bool text) {
        if (!position.line || position.line > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()))
            limit(position, "physical source line exceeds positive int32");
        pending = ScriptTag{text ? "print" : "", {}, document.source, static_cast<std::int32_t>(position.line)};
        offset = position.byte;
        positional_index = 0;
        block_bytes = pending.name.size() + pending.source.size();
    }
    void add_bytes(std::size_t count, const peg::position& position) {
        if (count > maximum_tag_bytes - block_bytes)
            limit(position, "tag string payload exceeds 64 KiB including source");
        block_bytes += count;
    }
    std::size_t checked_bytes(const ScriptTag& block, const peg::position& position) const {
        try { return validate_tag(block); }
        catch (const std::length_error& error) { limit(position, error.what()); }
        catch (const std::invalid_argument& error) { invalid(position, error.what()); }
    }
    void emit(ScriptTag block, const peg::position& position, std::size_t byte_offset) {
        record_budget(position);
        const auto size = checked_bytes(block, position);
        if (size > maximum_decoded_bytes - decoded_bytes)
            limit(position, "decoded string payload exceeds 16 MiB including source copies");
        decoded_bytes += size;
        document.blocks.push_back(std::move(block));
        document.record_offsets.push_back(byte_offset);
    }
    void target(std::size_t block, std::size_t index, const peg::position& position) {
        auto& command = document.blocks.at(block);
        auto& text = command.parameters.at(std::string(conditional_index_key));
        const auto old_size = text.size();
        text = std::to_string(index);
        checked_bytes(command, position);
        decoded_bytes -= old_size;
        if (text.size() > maximum_decoded_bytes - decoded_bytes)
            limit(position, "generated conditional targets exceed decoded payload budget");
        decoded_bytes += text.size();
    }
    void condition(const peg::position& position) {
        pending.parameters.emplace(std::string(conditional_index_key), "0");
        emit(std::move(pending), position, offset);
    }
    void exit(ConditionalLayer& layer, const peg::position& position) {
        const auto index = document.blocks.size();
        ScriptTag jump{std::string(conditional_goto_name), {{std::string(conditional_index_key), "0"}},
                       document.source, 0};
        emit(std::move(jump), position, offset);
        layer.exits.push_back(index);
    }
    void finish(const peg::position& position) {
        checked_bytes(pending, position);
        if (pending.name == "loop" || pending.name == "/loop") {
            invalid(position, "structural loop lowering is unsupported");
        } else if (pending.name == "if") {
            const auto index = document.blocks.size();
            condition(position);
            conditionals.push_back({index, {}, false, position});
        } else if (pending.name == "elseif" || pending.name == "else") {
            if (conditionals.empty()) invalid(position, "conditional branch has no opening if");
            auto& layer = conditionals.back();
            if (layer.has_else) invalid(position, "conditional branch follows else");
            // A completed body must skip later branches; false enters after goto.
            exit(layer, position);
            target(layer.condition, document.blocks.size(), position);
            if (pending.name == "elseif") {
                layer.condition = document.blocks.size();
                condition(position);
            } else {
                layer.has_else = true;
            }
        } else if (pending.name == "/if") {
            if (conditionals.empty()) invalid(position, "conditional close has no opening if");
            const auto& layer = conditionals.back();
            const auto end = document.blocks.size();
            if (!layer.has_else) target(layer.condition, end, position);
            for (const auto block : layer.exits) target(block, end, position);
            conditionals.pop_back();
        } else {
            emit(std::move(pending), position, offset);
        }
    }
};

std::string identifier_value(std::string_view value, const peg::position& position) {
    if (value.size() > maximum_identifier_bytes) limit(position, "identifier exceeds 128 bytes");
    return std::string(value);
}

// Syntax has already proved each escape has one complete literal character.
std::string literal_value(std::string_view raw, const peg::position& position, bool first_literal) {
    std::string result;
    for (std::size_t index = 0; index < raw.size(); ++index) {
        if (raw[index] == '\\' && !(first_literal && index == 0)) ++index;
        if (result.size() == maximum_value_bytes) limit(position, "decoded value exceeds 16 KiB");
        result.push_back(raw[index]);
    }
    return result;
}

template<class Rule> struct action : peg::nothing<Rule> {};
template<> struct action<grammar::tag_start> {
    template<class Input> static void apply(const Input& input, Decoding& state) { state.begin(input.position(), false); }
};
template<> struct action<grammar::text_start> {
    template<class Input> static void apply(const Input& input, Decoding& state) { state.begin(input.position(), true); }
};
template<> struct action<grammar::plain_text_start> : action<grammar::text_start> {};
template<> struct action<grammar::mark_start> {
    template<class Input> static void apply(const Input& input, Decoding& state) {
        state.begin(input.position(), false);
        state.pending.name = "@";
        state.add_bytes(1, input.position());
    }
};
template<> struct action<grammar::mark> {
    template<class Input> static void apply(const Input& input, Decoding& state) { state.finish(input.position()); }
};
template<> struct action<grammar::tag_name> {
    template<class Input> static void apply(const Input& input, Decoding& state) {
        const auto value = input.string_view();
        if (value == "/lua") invalid(input.position(), "isolated Lua closing tag");
        if (value == "lua") invalid(input.position(), "Lua requires a [lua]...[/lua] raw body without header fields");
        state.pending.name = identifier_value(value, input.position());
        state.add_bytes(value.size(), input.position());
    }
};
template<> struct action<grammar::field_key> {
    template<class Input> static void apply(const Input& input, Decoding& state) {
        state.key = identifier_value(input.string_view(), input.position());
        if (state.pending.parameters.find(state.key) != state.pending.parameters.end())
            invalid(input.position(), "duplicate named key");
        if (state.pending.parameters.size() == maximum_attributes)
            limit(input.position(), "named field count exceeds 128");
    }
};
template<> struct action<grammar::value> {
    template<class Input> static void apply(const Input& input, Decoding& state) {
        auto raw = input.string_view();
        const bool quoted = raw.front() == '"';
        if (quoted) raw = raw.substr(1, raw.size() - 2);
        if (!quoted && raw.size() > maximum_value_bytes) limit(input.position(), "bare value exceeds 16 KiB");
        auto value = quoted ? literal_value(raw, input.position(), false) : std::string(raw);
        state.add_bytes(state.key.size() + value.size(), input.position());
        state.pending.parameters.emplace(std::move(state.key), std::move(value));
    }
};
template<> struct action<grammar::positional_value> {
    template<class Input> static void apply(const Input& input, Decoding& state) {
        if (state.pending.parameters.size() == maximum_attributes)
            limit(input.position(), "field count exceeds 128");
        const auto raw = input.string_view();
        if (raw.size() > maximum_value_bytes) limit(input.position(), "positional value exceeds 16 KiB");
        auto key = std::to_string(state.positional_index++);
        state.add_bytes(key.size() + raw.size(), input.position());
        state.pending.parameters.emplace(std::move(key), std::string(raw));
    }
};
template<> struct action<grammar::tag> {
    template<class Input> static void apply(const Input& input, Decoding& state) { state.finish(input.position()); }
};
template<> struct action<grammar::lua_open> {
    template<class Input> static void apply(const Input& input, Decoding& state) {
        state.begin(input.position(), false);
        state.pending.name = "lua";
        state.add_bytes(3, input.position());
    }
};
template<> struct action<grammar::lua_body> {
    template<class Input> static void apply(const Input& input, Decoding& state) {
        const auto raw = input.string_view();
        if (raw.size() > maximum_value_bytes) limit(input.position(), "raw Lua body exceeds 16 KiB");
        state.add_bytes(6 + raw.size(), input.position());
        state.pending.parameters.emplace("script", std::string(raw));
    }
};
template<> struct action<grammar::lua_tag> {
    template<class Input> static void apply(const Input& input, Decoding& state) { state.finish(input.position()); }
};
template<> struct action<grammar::text_payload> {
    template<class Input> static void apply(const Input& input, Decoding& state) {
        auto value = literal_value(input.string_view(), input.position(), true);
        state.add_bytes(4 + value.size(), input.position());
        state.pending.parameters.emplace("data", std::move(value));
    }
};
template<> struct action<grammar::plain_text_payload> : action<grammar::text_payload> {};
template<> struct action<grammar::text> {
    template<class Input> static void apply(const Input& input, Decoding& state) { state.finish(input.position()); }
};
template<> struct action<grammar::plain_text> : action<grammar::text> {};
template<> struct action<grammar::label_name> {
    template<class Input> static void apply(const Input& input, Decoding& state) {
        state.key = identifier_value(input.string_view(), input.position());
    }
};
template<> struct action<grammar::label> {
    template<class Input> static void apply(const Input& input, Decoding& state) {
        auto name = std::move(state.key);
        if (state.document.labels.find(name) != state.document.labels.end())
            invalid(input.position(), "duplicate label");
        state.label_budget(input.position());
        if (name.size() > maximum_decoded_bytes - state.decoded_bytes)
            limit(input.position(), "decoded string payload exceeds 16 MiB including labels");
        state.decoded_bytes += name.size();
        state.document.labels.emplace(std::move(name), state.document.blocks.size());
    }
};
#include "iet_native.inc"
}

IetDocument decode_iet(std::string_view bytes, std::string_view source_key) {
    if (bytes.size() > maximum_file_bytes) throw std::length_error("IET input exceeds 8 MiB");
    Decoding state;
    state.document.source = source_name(source_key);
    state.decoded_bytes = state.document.source.size();
    const auto* begin = bytes.empty() ? "" : bytes.data();
    peg::memory_input<peg::tracking_mode::eager, peg::eol::lf> encoding(begin, bytes.size(), state.document.source);
    try { peg::parse<grammar::encoding>(encoding); }
    catch (const peg::parse_error& error) {
        invalid(error.positions().front(), "input requires valid UTF-8 with printable ASCII, HT and LF/CRLF");
    }
    peg::memory_input<peg::tracking_mode::eager, peg::eol::lf> input(begin, bytes.size(), state.document.source);
    try { peg::parse<grammar::complete, action>(input, state); }
    catch (const peg::parse_error& error) {
        invalid(error.positions().front(), "malformed or unsupported strict IET record");
    }
    if (!state.conditionals.empty())
        invalid(state.conditionals.back().opened, "conditional if has no closing /if");
    return std::move(state.document);
}
IetDocument decode_iet(std::string_view bytes, std::string_view source_key,
                       const IetParserOptions& options) {
    if (bytes.size() > maximum_file_bytes) throw std::length_error("IET input exceeds 8 MiB");
    return NativeIetReader(bytes, source_key, options).parse();
}
IetParser::IetParser(IetParserOptions options) : options_(options) {
    set_charset(options.charset);
    if (options.tag_configuration) tag_configuration_ = *options.tag_configuration;
    options_.tag_configuration = nullptr;
    // Validate the same hard bounds even before the first scan.
    (void)NativeIetReader({}, "parser-validation", options_);
}
void IetParser::set_charset(EngineCharset charset) {
    options_.charset = engine_charset(static_cast<std::int32_t>(charset));
}
void IetParser::set_tag_configuration(std::optional<IniDocument> document) {
    tag_configuration_ = std::move(document);
}
IetDocument IetParser::parse(std::string_view bytes, std::string_view source_key) const {
    auto options = options_;
    options.tag_configuration = tag_configuration_ ? &*tag_configuration_ : nullptr;
    return decode_iet(bytes, source_key, options);
}
}
