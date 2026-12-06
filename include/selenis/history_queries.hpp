// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include "font_state.hpp"
#include "variables.hpp"
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {
using CapturedHistory = std::vector<ScriptTag>;
// Owned copies from the actual history owner, read at command consumption.
// nullopt means a missing source; an empty vector means a present empty source.
// Providers must return normally/throw C++, without Lua calls or store mutation.
using BacklogTagsQuery = std::function<std::optional<CapturedHistory>(std::size_t)>;
using MessageTagsQuery = std::function<std::optional<CapturedHistory>(std::string_view)>;
using BacklogFontsQuery = std::function<std::optional<FontStack>(std::size_t)>;
using MessageFontsQuery = std::function<std::optional<FontStack>(std::string_view)>;

// Explicit first-profile project limits, not recovered native maxima.
inline constexpr std::size_t maximum_history_query_string_bytes = 16384;
inline constexpr std::size_t maximum_history_query_tags = VariableStore::maximum_entries - 1;

// Ordinary captured blocks only. Names/keys are nonempty printable ASCII
// without comma/backslash; values are validated text in the recorded charset.
// Traverse the ordered map and escape commas after conversion to the output charset.
// Source/line/provenance are not serialized. No expansion or font reconstruction.
std::string format_captured_history_tag(const ScriptTag& tag, EngineCharset charset = EngineCharset::utf8);

// String prefix.0... followed by Integer prefix.size, in an owned staged store.
// Preserves the parent and stale indexed suffixes; publishes only once.
void publish_captured_history(VariableStore& store, std::string_view prefix,
                              const CapturedHistory& tags,
                              VariableTarget target = VariableTarget::main,
                              const FontStack* start_fonts = nullptr,
                              EngineCharset charset = EngineCharset::utf8);
}
