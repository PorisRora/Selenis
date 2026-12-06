// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include "variables.hpp"
#include "audio.hpp"
#include "executable_parameters.hpp"
#include "history_queries.hpp"
#include "text_metrics.hpp"
#include "encoding.hpp"
#include "file_timestamp.hpp"
#include <cstdint>
#include <functional>
#include <optional>

namespace selenis {
// Final parameter strings, after dollar evaluation and any source filter.
// Ordinary data, text/existence systems, or explicit embedding queries.
// Resource aliases and provider access belong to the embedding callback.
// The default UTF-8 profile retains the strict text-value domain. An explicit
// CP932 owner accepts bounded raw operands/results. length/substr exact "1"
// consume the owner's C-prefix charset spans; absent/exact "0" use bytes.
// find returns a byte offset. substr retains the pre-mode byte-range gate;
// byte slices that break UTF-8 are rejected by the ordinary text setter.
// Native explode uses the shared literal delimiter/skip-set scanner, not Lua
// patterns. Selector/identifier/provider boundaries are unchanged.
using ResourceExists = std::function<bool(std::string_view)>;
using SoundInfoQuery = std::function<std::optional<SoundInfo>(std::string_view)>;
// Absent id selects the manager slot; present-empty id remains an SE lookup.
using DefaultSoundInfoQuery = std::function<SoundInfo()>;
// Honest embedding platform metadata; no implicit reference/runtime identity.
using PlatformStringQuery = std::function<std::string()>;
// Explicit embedding window-state query. Empty means unsupported, not windowed.
// Providers must return normally or throw C++; no Lua calls or store mutation.
using FullscreenQuery = std::function<bool()>;
using UnixTimeQuery = std::function<std::int64_t()>;
using BacklogSizeQuery = std::function<std::size_t()>;
// Sparse typed fields from an actual layer owner. Missing layers return nullopt;
// unsupported layer/property domains throw before any variable publication.
using LayerInfoFields = std::map<std::string, ScriptValue>;
using LayerInfoQuery = std::function<std::optional<LayerInfoFields>(std::string_view)>;
using MessageTextMetricsQuery = std::function<TextLogicalMetrics()>;
// Owned logical Stage dimensions supplied by the embedding, not window pixels.
struct ScreenDimensions {
    std::int32_t width = 0;
    std::int32_t height = 0;
};
// Final optional availability is for an actual embedding backend; Runtime
// supplies false for its absent composition. It does not instantiate a Player.
void execute_variable_command(VariableStore& store, const ScriptTag& tag,
                              const ResourceExists& resource_exists = {},
                              const SoundInfoQuery& sound_info = {},
                              const PlatformStringQuery& platform_string = {},
                              std::optional<ScreenDimensions> screen_dimensions = std::nullopt,
                              const FullscreenQuery& fullscreen = {},
                              const ExecutableParametersQuery& executable_parameters = {},
                              std::optional<bool> emote_backend_available = std::nullopt,
                              const BacklogSizeQuery& backlog_size = {},
                              const DefaultSoundInfoQuery& default_sound_info = {},
                              const LayerInfoQuery& layer_info = {},
                              const BacklogTagsQuery& backlog_tags = {},
                              const MessageTagsQuery& message_tags = {},
                              const ResourceExists& save_resource_exists = {},
                              const MessageTextMetricsQuery& message_metrics = {},
                              const BacklogFontsQuery& backlog_fonts = {},
                              const MessageFontsQuery& message_fonts = {},
                              EngineCharset charset = EngineCharset::utf8,
                              const FileTimestampQuery& file_timestamp = {},
                              const UnixTimeQuery& unix_time = {});
}
