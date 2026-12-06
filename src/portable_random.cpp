// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/portable_random.hpp"
#include <charconv>
#include <limits>
#include <locale>
#include <sstream>
#include <stdexcept>
#include <type_traits>
#include <utility>

#define SELENIS_RANDOM_STRINGIFY_INNER(value) #value
#define SELENIS_RANDOM_STRINGIFY(value) SELENIS_RANDOM_STRINGIFY_INNER(value)

namespace selenis {
class PortableRandomAccess {
public:
    static const std::mt19937& engine(const RandomGenerator& source) noexcept { return source.generator_; }
    static std::mt19937& engine(RandomGenerator& target) noexcept { return target.generator_; }
};
namespace {
void validate_limits(PortableRandomLimits limits) {
    if (!limits.state_bytes || limits.state_bytes > PortableRandomLimits::maximum_state_bytes)
        throw std::invalid_argument("portable random state limit is invalid");
}
void require_profile() {
    if (portable_random_representation().empty())
        throw std::runtime_error("portable random state has no adapter for this standard library");
}
// The accepted libstdc++ profile has 624 uint32 state words followed by a cursor
// in [0,624]. Preflight every token before invoking the library extraction API,
// whose internal cursor must never receive arbitrary untrusted numeric input.
void validate_text(std::string_view text, PortableRandomLimits limits) {
    validate_limits(limits);
    if (text.size() > limits.state_bytes)
        throw std::length_error("portable random state exceeds its byte budget");
    if (text.empty()) throw std::invalid_argument("portable random state is empty");
    std::size_t offset = 0, count = 0;
    bool nonzero = false;
    while (offset < text.size()) {
        const auto begin = offset;
        while (offset < text.size() && text[offset] >= '0' && text[offset] <= '9') ++offset;
        if (begin == offset || offset - begin > 10
            || (offset - begin > 1 && text[begin] == '0'))
            throw std::invalid_argument("portable random state has a noncanonical token");
        std::uint32_t value = 0;
        const auto parsed = std::from_chars(text.data() + begin, text.data() + offset, value);
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + offset)
            throw std::invalid_argument("portable random state word is outside uint32");
        if (count < std::mt19937::state_size) nonzero = nonzero || value != 0;
        else if (count != std::mt19937::state_size || value > std::mt19937::state_size)
            throw std::invalid_argument("portable random state cursor is invalid");
        ++count;
        if (offset < text.size()) {
            if (text[offset] != ' ' || ++offset == text.size())
                throw std::invalid_argument("portable random state delimiter is invalid");
        }
    }
    if (count != std::mt19937::state_size + 1 || !nonzero)
        throw std::invalid_argument("portable random state has an invalid state shape");
}
std::string write_engine(const std::mt19937& engine, PortableRandomLimits limits) {
    std::ostringstream stream;
    stream.imbue(std::locale::classic());
    stream << engine;
    if (!stream) throw std::runtime_error("portable random state output failed");
    auto result = stream.str();
    validate_text(result, limits);
    return result;
}
}
std::string_view portable_random_representation() noexcept {
#if defined(_GLIBCXX_RELEASE) && defined(__GLIBCXX__)
    return "gnu-libstdc++/" SELENIS_RANDOM_STRINGIFY(_GLIBCXX_RELEASE) "/"
           SELENIS_RANDOM_STRINGIFY(__GLIBCXX__) "/mt19937-624-words-cursor/v1";
#else
    return {};
#endif
}
PortableRandomState export_portable_random_state(const RandomGenerator& source, PortableRandomLimits limits) {
    require_profile();
    validate_limits(limits);
    PortableRandomState state;
    state.algorithm = PortableRandomState::algorithm_id;
    state.representation = portable_random_representation();
    state.engine_state = write_engine(PortableRandomAccess::engine(source), limits);
    return state;
}
RandomGenerator prepare_portable_random_state(const PortableRandomState& state, PortableRandomLimits limits) {
    require_profile();
    if (state.version != PortableRandomState::current_version
        || state.algorithm != PortableRandomState::algorithm_id
        || state.representation != portable_random_representation())
        throw std::invalid_argument("portable random state version, algorithm or representation differs");
    validate_text(state.engine_state, limits);
    RandomGenerator candidate;
    std::istringstream stream(state.engine_state);
    stream.imbue(std::locale::classic());
    stream >> PortableRandomAccess::engine(candidate);
    if (stream.fail() || stream.peek() != std::char_traits<char>::eof())
        throw std::invalid_argument("portable random state was not completely consumed");
    if (write_engine(PortableRandomAccess::engine(candidate), limits) != state.engine_state)
        throw std::invalid_argument("portable random state changed during decoding");
    return candidate;
}
void restore_portable_random_state(RandomGenerator& target, const PortableRandomState& state,
                                  PortableRandomLimits limits) {
    static_assert(std::is_nothrow_move_assignable_v<RandomGenerator>);
    auto candidate = prepare_portable_random_state(state, limits);
    target = std::move(candidate);
}
}

#undef SELENIS_RANDOM_STRINGIFY
#undef SELENIS_RANDOM_STRINGIFY_INNER
