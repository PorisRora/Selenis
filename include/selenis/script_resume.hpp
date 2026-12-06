// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/scripts.hpp"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace selenis {
struct ScriptResumeFrame {
    std::string file;
    // Signed ingress preserves rejection of negative native caret values.
    std::int32_t index = 0;
    std::optional<ScriptTag> anchor;
};
enum class ScriptResumeOutcome { unanchored, kept, relocated };
struct ScriptResumeResolution {
    ScriptPosition position;
    ScriptResumeOutcome outcome = ScriptResumeOutcome::unanchored;
};
struct ScriptResumePlan {
    // Same order as input; no implicit caller/live ordering or token creation.
    std::vector<ScriptResumeResolution> frames;
    std::size_t payload_bytes = 0;
    std::size_t block_comparisons = 0;
};

// Pure, serial resolver against actual registered programs. Complete input and
// index preflight precedes owning result copies or block comparisons. Positive
// anchors compare line/name/parameters, excluding source and project flags.
// Inactive anchors are still validated and charged; unanchored EOF is allowed.
// Missing programs, negative/out-of-range indices, anchored EOF and unmatched
// positive anchors throw. No loading, dispatch, queue access or checkpoint edit.
ScriptResumePlan resolve_script_resume(
    const ScriptScheduler& programs, const std::vector<ScriptResumeFrame>& frames,
    std::size_t maximum_payload = ScriptScheduler::maximum_checkpoint_bytes);
}
