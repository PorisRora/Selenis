// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/expressions.hpp"
#include "variant_numeric.hpp"
#include <tao/pegtl.hpp>
#include <charconv>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace selenis {
namespace {
namespace peg = tao::pegtl;

struct whitespace : peg::star<peg::one<'\t', '\n', '\r', ' '>> {};
struct sign : peg::seq<peg::one<'+', '-'>, whitespace> {};
struct hexadecimal : peg::seq<peg::one<'0'>, peg::one<'x', 'X'>,
                              peg::plus<peg::ascii::xdigit>> {};
struct decimal : peg::plus<peg::ascii::digit> {};
struct literal : peg::seq<peg::opt<sign>, peg::sor<hexadecimal, decimal>> {};
struct quote : peg::one<'\''> {};
struct string_character : peg::seq<peg::not_at<peg::one<'\'', '\\'>>,
                                   peg::utf8::ranges<0x20, 0x7e, 0xa0, 0x10ffff>> {};
struct string_literal : peg::if_must<quote, peg::star<string_character>, quote> {};
struct name_character : peg::sor<peg::ascii::alnum, peg::one<'_', '.'>> {};
struct name_head : peg::seq<peg::sor<peg::ascii::alpha, peg::one<'_'>>,
                            peg::star<name_character>> {};
struct name_suffix : peg::plus<name_character> {};
struct logical_or;
struct open_group : peg::one<'('> {};
struct close_group : peg::one<')'> {};
struct group : peg::if_must<open_group, whitespace, logical_or, close_group> {};
struct computed_part : peg::if_must<open_group, whitespace, logical_or, close_group> {};
struct name : peg::seq<name_head, peg::star<peg::seq<computed_part, peg::opt<name_suffix>>>> {};
struct atom : peg::seq<peg::sor<group, literal, string_literal, name>, whitespace> {};

template<class Operator, class Right>
struct tail : peg::if_must<Operator, whitespace, Right> {};
struct multiply : tail<peg::one<'*'>, atom> {};
struct divide : tail<peg::one<'/'>, atom> {};
struct remainder : tail<peg::one<'%'>, atom> {};
struct product : peg::seq<atom, peg::star<peg::sor<multiply, divide, remainder>>> {};
struct add : tail<peg::one<'+'>, product> {};
struct subtract : tail<peg::one<'-'>, product> {};
struct sum : peg::seq<product, peg::star<peg::sor<add, subtract>>> {};
struct less_equal : tail<peg::string<'<', '='>, sum> {};
struct greater_equal : tail<peg::string<'>', '='>, sum> {};
struct less : tail<peg::one<'<'>, sum> {};
struct greater : tail<peg::one<'>'>, sum> {};
struct relation : peg::seq<sum, peg::star<peg::sor<less_equal, greater_equal, less, greater>>> {};
struct equal : tail<peg::string<'=', '='>, relation> {};
struct unequal : tail<peg::string<'!', '='>, relation> {};
struct equality : peg::seq<relation, peg::star<peg::sor<equal, unequal>>> {};
struct conjunction : tail<peg::string<'&', '&'>, equality> {};
struct logical_and : peg::seq<equality, peg::star<conjunction>> {};
struct disjunction : tail<peg::string<'|', '|'>, logical_and> {};
struct logical_or : peg::seq<logical_and, peg::star<disjunction>> {};
struct complete : peg::must<whitespace, logical_or, peg::eof> {};

struct Evaluation {
    std::vector<ScriptValue> values;
    std::vector<std::string> pending_names;
    std::size_t depth = 0;
    bool constants_only;
    const ExpressionResolver& resolver;
};

void append_name(Evaluation& state, std::string_view fragment) {
    if (state.pending_names.empty()) throw std::logic_error("expression name stack underflow");
    auto& name = state.pending_names.back();
    if (fragment.size() > 128 - name.size()) {
        throw std::invalid_argument("computed variable name exceeds 128 bytes");
    }
    name.append(fragment.data(), fragment.size());
}

std::int32_t checked(std::int64_t value) {
    if (value < std::numeric_limits<std::int32_t>::min() ||
        value > std::numeric_limits<std::int32_t>::max()) {
        throw std::overflow_error("integer expression exceeds int32 range");
    }
    return static_cast<std::int32_t>(value);
}

enum class Operation { multiply, divide, remainder, add, subtract, less_equal,
                       greater_equal, less, greater, equal, unequal, conjunction, disjunction };

std::int32_t calculate(Operation op, std::int32_t left, std::int32_t right) {
    const auto a = static_cast<std::int64_t>(left);
    const auto b = static_cast<std::int64_t>(right);
    if (op == Operation::divide || op == Operation::remainder) {
        if (right == 0) throw std::invalid_argument("integer expression divides by zero");
        if (left == std::numeric_limits<std::int32_t>::min() && right == -1) {
            throw std::overflow_error("integer expression division exceeds int32 range");
        }
    }
    switch (op) {
    case Operation::multiply: return checked(a * b);
    case Operation::divide: return checked(a / b);
    case Operation::remainder: return checked(a % b);
    case Operation::add: return checked(a + b);
    case Operation::subtract: return checked(a - b);
    case Operation::less_equal: return left <= right;
    case Operation::greater_equal: return left >= right;
    case Operation::less: return left < right;
    case Operation::greater: return left > right;
    case Operation::equal: return left == right;
    case Operation::unequal: return left != right;
    case Operation::conjunction: return left != 0 && right != 0;
    case Operation::disjunction: return left != 0 || right != 0;
    }
    throw std::logic_error("unknown integer expression operation");
}

bool is_numerical(const ScriptValue& value) noexcept {
    if (std::holds_alternative<std::int32_t>(value)) return true;
    return detail::variant_string_is_numerical(std::get<std::string>(value));
}

std::int32_t integer_value(const ScriptValue& value) {
    if (const auto* integer = std::get_if<std::int32_t>(&value)) return *integer;
    // Native arithmetic/relations call GetInteger without IsNumerical.
    return detail::variant_string_integer(std::get<std::string>(value));
}

constexpr std::size_t maximum_result_bytes = 16384;
void validate_expression_result(const ScriptValue& value) {
    // E-35: a stored String is a length-bearing value, separate from the
    // expression source/literal grammar and downstream text/ID consumers.
    if (const auto* bytes = std::get_if<std::string>(&value)) {
        if (bytes->size() > (is_native_pluto_blob(*bytes) ? maximum_pluto_variable_bytes : maximum_result_bytes))
            throw std::length_error("expression string exceeds 16 KiB byte budget [size="
                + std::to_string(bytes->size()) + ']');
    }
}
std::string_view concatenation_bytes(const ScriptValue& value, char (&integer)[12]) {
    if (const auto* bytes = std::get_if<std::string>(&value)) return *bytes;
    const auto converted = std::to_chars(integer, integer + sizeof(integer), std::get<std::int32_t>(value));
    if (converted.ec != std::errc{}) throw std::logic_error("int32 concatenation buffer extent differs");
    return {integer, static_cast<std::size_t>(converted.ptr - integer)};
}
ScriptValue calculate_value(Operation op, const ScriptValue& left, const ScriptValue& right) {
    if ((op == Operation::equal || op == Operation::unequal) &&
        (std::holds_alternative<std::string>(left) || std::holds_alternative<std::string>(right))) {
        const bool same = script_value_text(left) == script_value_text(right);
        return std::int32_t(op == Operation::equal ? same : !same);
    }
    if (op == Operation::add && (!is_numerical(left) || !is_numerical(right))) {
        char left_integer[12]{}, right_integer[12]{};
        const auto left_bytes = concatenation_bytes(left, left_integer);
        const auto right_bytes = concatenation_bytes(right, right_integer);
        if (left_bytes.size() > maximum_result_bytes
            || right_bytes.size() > maximum_result_bytes - left_bytes.size())
            throw std::length_error("expression concatenation exceeds 16 KiB byte budget");
        std::string concatenated;
        concatenated.reserve(left_bytes.size() + right_bytes.size());
        concatenated.append(left_bytes.data(), left_bytes.size());
        concatenated.append(right_bytes.data(), right_bytes.size());
        return ScriptValue(std::in_place_type<std::string>, std::move(concatenated));
    }
    const auto a = integer_value(left);
    // RHS parsing/resolution/inner arithmetic already happened. Only this
    // conversion is gated by native logical reduction (not language laziness).
    if (op == Operation::conjunction && a == 0) return std::int32_t{0};
    if (op == Operation::disjunction && a != 0) return std::int32_t{1};
    const auto b = integer_value(right);
    return calculate(op, a, b);
}

template<class Rule> struct action : peg::nothing<Rule> {};
template<> struct action<literal> {
    template<class Input>
    static void apply(const Input& input, Evaluation& state) {
        auto text = input.string_view();
        const bool negative = text.front() == '-';
        if (text.front() == '+' || negative) {
            text.remove_prefix(1);
            while (!text.empty() && (text.front() == '\t' || text.front() == '\n' ||
                                    text.front() == '\r' || text.front() == ' ')) {
                text.remove_prefix(1);
            }
        }
        int base = 10;
        if (text.size() >= 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
            base = 16;
            text.remove_prefix(2);
        }
        std::uint64_t magnitude = 0;
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), magnitude, base);
        const auto maximum = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
        if (parsed.ec == std::errc::result_out_of_range ||
            magnitude > maximum) {
            throw std::overflow_error("integer literal exceeds bounded signed 64-bit range");
        }
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) {
            throw std::invalid_argument("invalid integer literal");
        }
        // Rev3294 parses the unsigned token as a finite ARM64 long, stores its
        // low32, then applies a separate 32-bit unary NEG. Keep libc overflow
        // outside this bounded literal path; binary arithmetic stays checked.
        state.values.push_back(detail::variant_low_integer(magnitude, negative));
    }
};
template<> struct action<string_literal> {
    template<class Input>
    static void apply(const Input& input, Evaluation& state) {
        if (state.constants_only) throw std::invalid_argument("strings are disabled in integer constant expressions");
        auto text = input.string_view();
        text.remove_prefix(1);
        text.remove_suffix(1);
        ScriptValue value = std::string(text);
        validate_script_value(value);
        state.values.push_back(std::move(value));
    }
};
template<> struct action<name_head> {
    template<class Input>
    static void apply(const Input& input, Evaluation& state) {
        if (state.constants_only) throw std::invalid_argument("names are disabled in integer constant expressions");
        state.pending_names.emplace_back();
        append_name(state, input.string_view());
    }
};
template<> struct action<name_suffix> {
    template<class Input>
    static void apply(const Input& input, Evaluation& state) {
        append_name(state, input.string_view());
    }
};
template<> struct action<computed_part> {
    static void apply0(Evaluation& state) {
        if (state.values.empty()) throw std::logic_error("computed name result stack underflow");
        const auto text = script_value_text(state.values.back());
        state.values.pop_back();
        append_name(state, text);
    }
};
template<> struct action<name> {
    static void apply0(Evaluation& state) {
        if (state.pending_names.empty()) throw std::logic_error("expression name stack underflow");
        auto name = std::move(state.pending_names.back());
        state.pending_names.pop_back();
        validate_variable_name(name);
        if (!state.resolver) throw std::invalid_argument("expression name requires a resolver");
        auto value = state.resolver(name);
        try { validate_expression_result(value); }
        catch (const std::length_error& error) {
            throw std::length_error(std::string(error.what()) + " [op=expression-read name=" + name + ']');
        }
        state.values.push_back(std::move(value));
    }
};
template<> struct action<open_group> {
    static void apply0(Evaluation& state) {
        if (++state.depth > 32) throw std::length_error("integer expression nesting exceeds 32");
    }
};
template<> struct action<close_group> {
    static void apply0(Evaluation& state) { --state.depth; }
};

// Committed operator tails fold only after the complete RHS has been evaluated.
template<Operation Op> struct fold {
    static void apply0(Evaluation& state) {
        if (state.values.size() < 2) throw std::logic_error("integer expression stack underflow");
        auto right = std::move(state.values.back());
        state.values.pop_back();
        state.values.back() = calculate_value(Op, state.values.back(), right);
    }
};
template<> struct action<multiply> : fold<Operation::multiply> {};
template<> struct action<divide> : fold<Operation::divide> {};
template<> struct action<remainder> : fold<Operation::remainder> {};
template<> struct action<add> : fold<Operation::add> {};
template<> struct action<subtract> : fold<Operation::subtract> {};
template<> struct action<less_equal> : fold<Operation::less_equal> {};
template<> struct action<greater_equal> : fold<Operation::greater_equal> {};
template<> struct action<less> : fold<Operation::less> {};
template<> struct action<greater> : fold<Operation::greater> {};
template<> struct action<equal> : fold<Operation::equal> {};
template<> struct action<unequal> : fold<Operation::unequal> {};
template<> struct action<conjunction> : fold<Operation::conjunction> {};
template<> struct action<disjunction> : fold<Operation::disjunction> {};

ScriptValue evaluate(std::string_view expression, bool constants_only, const ExpressionResolver& resolver) {
    if (expression.size() > 4096) throw std::length_error("integer expression exceeds 4096 bytes");
    if (expression.empty() || expression.find('\0') != std::string_view::npos) {
        throw std::invalid_argument("empty integer expression or embedded NUL");
    }
    Evaluation state{{}, {}, 0, constants_only, resolver};
    peg::memory_input<peg::tracking_mode::lazy> input(expression.data(), expression.size(), "integer expression");
    try {
        peg::parse<complete, action>(input, state);
    } catch (const peg::parse_error&) {
        throw std::invalid_argument("invalid or unsupported integer expression syntax");
    }
    if (state.values.size() != 1 || state.depth != 0 || !state.pending_names.empty()) {
        throw std::logic_error("integer expression did not produce one result");
    }
    return std::move(state.values.front());
}
}

ScriptValue evaluate_expression(std::string_view expression, const ExpressionResolver& resolver) {
    return evaluate(expression, false, resolver);
}

std::string evaluate_integer_expression(std::string_view expression) {
    const ExpressionResolver no_resolver;
    return std::to_string(std::get<std::int32_t>(evaluate(expression, true, no_resolver)));
}
}
