// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace selenis {
inline constexpr std::size_t maximum_autosave_field_bytes = 16 * 1024;
inline constexpr std::size_t maximum_save_source_bytes = 1024;

// Original scalar state, not a native snapshot or save service.
class AutosavePolicy {
public:
    std::int32_t mode() const noexcept { return mode_; }
    void reset() noexcept { mode_ = 0; }
    // Final expanded tag. Only complete allow="0"/"1"/"2" are consumed.
    // Returns whether the mode changed; never dispatches a save request.
    bool apply(const ScriptTag& tag);
private:
    std::int32_t mode_ = 0;
};

enum class SaveTrigger { story_status, termination, explicit_save };
struct SaveIntent {
    SaveTrigger trigger = SaveTrigger::story_status;
    std::int32_t autosave_mode = 0;
    // Empty name still represents a request: global/system work is separate.
    std::string file;
    // Preserve the two observed Save(name,bool,bool) arguments without
    // claiming the complete serialization meaning of either flag.
    bool native_first_flag = false;
    bool native_second_flag = false;
    std::string source;
    std::int32_t line = -1;
};

// Caller has already admitted an unsuppressed story-status save point.
// Explicit save requires tag.name="save"; only its file value is consumed.
// Every returned string is owned; no policy mutation or filesystem access.
SaveIntent resolve_save_intent(const AutosavePolicy& policy, SaveTrigger trigger,
                              const ScriptTag& tag = {});

using SaveIntentCallback = std::function<void(const SaveIntent&)>;
// Required synchronous consumer, invoked once, including empty-name requests.
// Callback exceptions propagate. Return means dispatch, never disk completion.
void dispatch_save_intent(const SaveIntent& intent, const SaveIntentCallback& callback);
}
