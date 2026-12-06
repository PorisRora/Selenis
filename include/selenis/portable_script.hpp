// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "capacity_defaults.hpp"
#include "scripts.hpp"
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace selenis {
// Original Bridge value description, not a native save format or a VM snapshot.
// Registry names are excluded from the logical-program fingerprint. Tag source
// metadata, labels, parser identifier policy and all tag fields are included.
struct PortableScriptProgram {
    std::uint32_t id = 0;
    std::string source_name;
    std::uint32_t blocks = 0, labels = 0;
    std::string content_sha1;
};
struct PortableScriptSoundWait {
    std::string name;
    std::uint64_t instance = 0; // Archive-local identity, never a target handle.
};
struct PortableScriptFrame {
    std::uint32_t program = 0, index = 0, variable_depth = 0;
    std::int32_t status = 0;
    std::optional<std::uint32_t> deadline;
    std::optional<PortableScriptSoundWait> sound_wait;
    ScriptTextWait text_wait = ScriptTextWait::none;
    std::vector<ScriptTag> commands;
    ScriptFrameOrigin origin = ScriptFrameOrigin::program;
    std::optional<std::uint32_t> resident;
};
struct PortableScriptState {
    static constexpr std::uint32_t current_version = 3;
    std::uint32_t version = current_version;
    IdentifierPolicy identifier_policy = IdentifierPolicy::strict_utf8;
    bool started = false;
    std::optional<std::uint32_t> clock;
    std::vector<PortableScriptProgram> programs;
    PortableScriptFrame live;
    std::vector<PortableScriptFrame> callers; // Oldest first.
    VariableState variables; // Exact typed main bank and ordered flat locals.
};
struct PortableScriptLimits {
    static constexpr std::size_t maximum_payload_bytes = capacity::registry_bytes + 2 * 1024 * 1024;
    std::size_t payload_bytes = maximum_payload_bytes;
};
struct PortableScriptSoundBinding {
    std::string name;
    std::uint64_t handle = 0;
};
struct PortableScriptBindings {
    // Rebinds frame references only. FIFO strings are preserved byte-for-byte:
    // the owning Runtime must retain the logical script/resource lookup required
    // by later call/jump tags, Lua bodies and variables; arbitrary replacement
    // of strings bearing the old registry name would change game semantics.
    std::map<std::uint32_t, std::string> programs;
    // Supplied by the owning media import, not a current-name lookup. Distinct
    // saved instances must remain distinct, including two with the same name.
    std::map<std::uint64_t, PortableScriptSoundBinding> sounds;
};
// Optional process-local capture metadata for the owning Audio export. Never
// serialize this map: its keys are source-service handles, not archive values.
struct PortableScriptCaptureBindings {
    std::map<std::uint64_t, std::uint64_t> sounds; // Source handle -> archive ID.
};
// Same logical identity recipe used by capture/import; no registry or Lua IO.
std::string portable_script_program_sha1(const std::vector<ScriptTag>& blocks,
    const std::map<std::string, std::size_t>& labels, IdentifierPolicy policy);

// No IO/Lua/media callbacks. Construction-thread serialized use is the caller's
// responsibility. Programs must already be registered in the destination.
PortableScriptState export_portable_script_state(const ScriptScheduler& scheduler,
    const CommandQueue& commands, const VariableStore& variables, PortableScriptLimits limits = {},
    PortableScriptCaptureBindings* captured = nullptr);
std::size_t portable_script_payload_bytes(const PortableScriptState& state,
    PortableScriptLimits limits = {});
// Fully validates and stages scheduler/FIFO/exact typed banks, then publishes
// all three through nonthrowing moves. Failure leaves all destination values
// untouched. No Prepared object can outlive the validated destination registry.
// Keeps captured clock and zero deadline sentinel unchanged; the owning Runtime
// must restore the same logical time for every state domain before its next frame.
// Text reasons require the owner's corresponding complete text-state import.
// Dialog/transition/fullscreen/video waits and unowned transient frames reject.
// Script2 retains owned queued handlers and drained return scopes, not a Lua VM stack.
void restore_portable_script_state(ScriptScheduler& scheduler, CommandQueue& commands,
    VariableStore& variables, const PortableScriptState& state,
    const PortableScriptBindings& bindings, PortableScriptLimits limits = {});

// The owning Runtime supplies a real capture lease; Views2 supplies a complete
// value graph; isolated prepare supplies fresh actual bindings. These overloads
// preserve the ordinary standalone rejection of view statuses.
PortableScriptState export_portable_script_state(const ScriptScheduler&, const CommandQueue&,
    const VariableStore&, const PortableScriptResidentCapture&, PortableScriptLimits = {},
    PortableScriptCaptureBindings* = nullptr);
std::size_t portable_script_payload_bytes(const PortableScriptState&,
    const PortableScriptResidentValues&, PortableScriptLimits = {});
void restore_portable_script_state(ScriptScheduler&, CommandQueue&, VariableStore&,
    const PortableScriptState&, const PortableScriptBindings&, const PortableScriptResidentValues&,
    const PortableScriptResidentBindings&, PortableScriptLimits = {});
// Shared typed/borrowed frame admission, with actual origin/waits still required.
std::int32_t portable_script_resident_status(std::int32_t, std::optional<std::uint32_t>,
    std::uint32_t, std::optional<std::uint32_t>, const PortableScriptResidentValues* = nullptr);
}
