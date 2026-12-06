// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/identifier_policy.hpp"
#include <tao/pegtl.hpp>
#include <stdexcept>
#include <string_view>

namespace selenis::detail {
inline IdentifierPolicy checked_identifier_policy(IdentifierPolicy policy) {
    if (policy != IdentifierPolicy::strict_utf8 && policy != IdentifierPolicy::bounded_bytes)
        throw std::invalid_argument("unsupported script identifier policy");
    return policy;
}

// Neither policy permits ASCII controls. bounded_bytes preserves high bytes.
inline bool valid_script_text(std::string_view text, std::size_t max_bytes, IdentifierPolicy policy) {
    if (text.empty() || text.size() > max_bytes) return false;
    switch (policy) {
    case IdentifierPolicy::bounded_bytes:
        for (const unsigned char byte : text)
            if (byte < 0x20 || byte == 0x7f) return false;
        return true;
    case IdentifierPolicy::strict_utf8:
        break;
    default:
        return false;
    }
    namespace peg = tao::pegtl;
    using character = peg::sor<peg::range<0x20, 0x7e>, peg::utf8::range<0x80, 0x10ffff>>;
    using complete = peg::seq<peg::plus<character>, peg::eof>;
    peg::memory_input<> input(text, "script name");
    return peg::parse<complete>(input);
}
inline bool valid_script_name(std::string_view text,
                              IdentifierPolicy policy = IdentifierPolicy::strict_utf8) {
    return valid_script_text(text, 128, policy);
}
}
