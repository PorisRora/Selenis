// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "values.hpp"
#include <functional>
#include <string>
#include <string_view>

namespace selenis {
using ExpressionResolver = std::function<ScriptValue(std::string_view)>;
// ASCII names with adjacent computed fragments and plain quoted strings.
// Resolves inner names first, then the validated complete flat name; no implicit store.
ScriptValue evaluate_expression(std::string_view expression, const ExpressionResolver& resolver = {});
// Integer constants only; strict syntax, magnitude<=INT64_MAX stored as low32,
// checked int32 arithmetic, eager RHS.
// Throws invalid_argument, overflow_error or length_error on rejected input.
std::string evaluate_integer_expression(std::string_view expression);
}
