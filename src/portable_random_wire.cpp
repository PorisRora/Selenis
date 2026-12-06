// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/portable_random_wire.hpp"
#include "portable_value_io.hpp"
#include <array>
#include <charconv>
#include <limits>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
using portable_detail::ValueReader;
constexpr std::string_view magic{"SELRAND\0", 8};
constexpr std::uint32_t wire_version = 1;
constexpr std::size_t header_bytes = 32, words = std::mt19937::state_size;
constexpr std::size_t maximum_metadata = 256;
static_assert(words == 624);
static_assert(header_bytes + 4 + PortableRandomState::algorithm_id.size() + 4 + maximum_metadata + 4 + words * 4 + 4
    <= PortableRandomWireLimits::maximum_wire_bytes);
struct EngineValue {
    std::array<std::uint32_t, words> state{};
    std::uint32_t cursor = 0;
    std::size_t text_bytes = 0;
};
void invalid(const char* message) { throw std::invalid_argument(message); }
void check_limits(PortableRandomWireLimits limits) {
    if (!limits.wire_bytes || limits.wire_bytes > PortableRandomWireLimits::maximum_wire_bytes
        || !limits.state.state_bytes || limits.state.state_bytes > PortableRandomLimits::maximum_state_bytes)
        invalid("invalid portable random wire/state budget");
}
void profile(std::string_view algorithm, std::string_view representation) {
    const auto accepted = portable_random_representation();
    if (accepted.empty()) throw std::runtime_error("portable random wire has no accepted standard-library adapter");
    if (algorithm != PortableRandomState::algorithm_id || representation != accepted)
        invalid("portable random wire algorithm or representation differs");
    if (algorithm.size() > maximum_metadata || representation.size() > maximum_metadata)
        invalid("portable random wire metadata is not representable");
}
std::size_t digits(std::uint32_t value) {
    std::size_t count = 1;
    while (value >= 10) { value /= 10; ++count; }
    return count;
}
EngineValue text_engine(std::string_view text, PortableRandomLimits limits) {
    if (text.size() > limits.state_bytes) throw std::length_error("portable random text exceeds its state budget");
    EngineValue engine; std::size_t at = 0; bool nonzero = false;
    for (std::size_t i = 0; i <= words; ++i) {
        const auto begin = at;
        while (at < text.size() && text[at] >= '0' && text[at] <= '9') ++at;
        if (begin == at || at - begin > 10 || (at - begin > 1 && text[begin] == '0'))
            invalid("portable random text has a noncanonical token");
        std::uint32_t value = 0;
        const auto parsed = std::from_chars(text.data() + begin, text.data() + at, value);
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + at) invalid("portable random text word exceeds uint32");
        if (i < words) {
            engine.state[i] = value; nonzero = nonzero || value != 0;
            if (at == text.size() || text[at++] != ' ') invalid("portable random text is missing a word delimiter");
        } else {
            if (value > words || at != text.size()) invalid("portable random text cursor or trailing shape differs");
            engine.cursor = value;
        }
    }
    if (!nonzero) invalid("portable random engine state is all zero");
    engine.text_bytes = text.size(); return engine;
}
struct View {
    std::string_view algorithm, representation;
    EngineValue engine;
};
View parse(std::string_view bytes, PortableRandomWireLimits limits) {
    ValueReader reader(bytes);
    if (reader.take(8) != magic || reader.number(4) != wire_version
        || reader.number(4) != PortableRandomState::current_version)
        invalid("unsupported portable random wire/DTO version");
    if (reader.number(8) != bytes.size() - header_bytes) invalid("portable random wire body length differs");
    if (reader.number(4) || reader.number(4)) invalid("portable random wire flags/reserved must be zero");
    View view; view.algorithm = reader.text(maximum_metadata); view.representation = reader.text(maximum_metadata);
    profile(view.algorithm, view.representation);
    if (reader.number(4) != words) invalid("portable random wire requires exactly 624 state words");
    bool nonzero = false;
    for (auto& word : view.engine.state) {
        word = static_cast<std::uint32_t>(reader.number(4)); nonzero = nonzero || word != 0;
        view.engine.text_bytes += digits(word) + 1;
    }
    view.engine.cursor = static_cast<std::uint32_t>(reader.number(4));
    if (view.engine.cursor > words || !nonzero || reader.remaining())
        invalid("portable random wire cursor/state shape or complete consume differs");
    view.engine.text_bytes += digits(view.engine.cursor);
    if (view.engine.text_bytes > limits.state.state_bytes)
        throw std::length_error("portable random decoded text exceeds its state budget");
    return view;
}
void append_number(std::string& text, std::uint32_t value) {
    char buffer[10]; const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
    if (result.ec != std::errc{}) throw std::logic_error("portable random canonical decimal conversion failed");
    text.append(buffer, static_cast<std::size_t>(result.ptr - buffer));
}
template<class Writer> void write(Writer& writer, const PortableRandomState& state,
    const EngineValue& engine, std::size_t body_bytes) {
    for (unsigned char byte : magic) writer.number(byte, 1);
    writer.number(wire_version, 4); writer.number(state.version, 4); writer.number(body_bytes, 8);
    writer.number(0, 4); writer.number(0, 4); writer.text(state.algorithm); writer.text(state.representation);
    writer.number(words, 4);
    for (auto word : engine.state) writer.number(word, 4);
    writer.number(engine.cursor, 4);
}
}
std::string encode_portable_random_state(const PortableRandomState& state, PortableRandomWireLimits limits) {
    check_limits(limits);
    if (state.version != PortableRandomState::current_version) invalid("unsupported portable random DTO version");
    profile(state.algorithm, state.representation);
    const auto engine = text_engine(state.engine_state, limits.state);
    portable_detail::ValueSize size(limits.wire_bytes); write(size, state, engine, 0);
    portable_detail::ValueWriter writer(size.size()); write(writer, state, engine, size.size() - header_bytes);
    return std::move(writer).finish();
}
PortableRandomState decode_portable_random_state(std::string_view bytes, PortableRandomWireLimits limits) {
    check_limits(limits);
    if (bytes.size() > limits.wire_bytes) throw std::length_error("portable random wire budget exceeded");
    if (bytes.size() < header_bytes) invalid("truncated portable random wire header");
    const auto view = parse(bytes, limits);
    PortableRandomState state;
    state.algorithm.assign(view.algorithm); state.representation.assign(view.representation);
    state.engine_state.reserve(view.engine.text_bytes);
    for (auto word : view.engine.state) { append_number(state.engine_state, word); state.engine_state.push_back(' '); }
    append_number(state.engine_state, view.engine.cursor);
    if (state.engine_state.size() != view.engine.text_bytes) throw std::logic_error("portable random text preflight accounting differs");
    return state;
}
}
