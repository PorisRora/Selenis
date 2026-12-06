// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "capacity_defaults.hpp"
#include "commands.hpp"
#include "identifier_policy.hpp"
#include "variables.hpp"
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {
struct ScriptPosition {
    std::string file;
    std::size_t index = 0;
};
struct ScriptSoundWait {
    std::string name;
    std::uint64_t handle = 0;
};
struct ScriptVideoWait {
    std::string name;
};
enum class ScriptTextWait { none, display, clear };
// A deadline is not itself a wait reason. Auto supplies the same clock field
// without setting the ordinary time flag.
enum class ScriptDeadlineKind : std::uint8_t { time, automode };
// Project-owned execution producer. No native enum/ABI is inferred here.
enum class ScriptFrameOrigin : std::uint8_t { program, event_handler };
// Project-owned activity identity. Only Runtime's real producer can mint it.
enum class ScriptResidentKind : std::uint8_t { hide = 0, backlog = 1 };
class RuntimeResidentAccess;
class RuntimeSlotResidentAccess;
class PortableScriptAccess;
class ScriptResidentActivity final {
public:
    ScriptResidentKind kind() const noexcept { return kind_; }
    std::int32_t previous_status() const noexcept { return previous_status_; }
    const std::optional<std::uint32_t>& entry_clock() const noexcept { return entry_clock_; }
    bool previous_touch_hold() const noexcept { return previous_touch_hold_; }
private:
    friend class RuntimeResidentAccess;
    ScriptResidentActivity(ScriptResidentKind kind, std::int32_t previous_status,
        std::optional<std::uint32_t> entry_clock, bool previous_touch_hold) noexcept
        : kind_(kind), previous_status_(previous_status), entry_clock_(entry_clock),
          previous_touch_hold_(previous_touch_hold) {}
    const ScriptResidentKind kind_;
    const std::int32_t previous_status_;
    const std::optional<std::uint32_t> entry_clock_;
    const bool previous_touch_hold_;
};
struct PortableScriptResidentValue {
    std::uint32_t id = 0; // Archive-local; zero is never an activity identity.
    ScriptResidentKind kind = ScriptResidentKind::hide;
    std::int32_t previous_status = 0;
    std::optional<std::uint32_t> entry_clock;
    bool previous_touch_hold = false;
};
// Distinct capture/value/import capabilities. No boolean can grant view ownership.
class PortableScriptResidentValues final {
public:
    const std::optional<PortableScriptResidentValue>& value() const noexcept { return value_; }
private:
    friend class RuntimeSlotResidentAccess;
    friend class RuntimeResidentAccess;
    friend class PortableScriptAccess;
    std::optional<PortableScriptResidentValue> value_;
};
class PortableScriptResidentCapture final {
private:
    friend class RuntimeResidentAccess;
    friend class PortableScriptAccess;
    std::shared_ptr<const ScriptResidentActivity> activity_;
    PortableScriptResidentValues values_;
};
class PortableScriptResidentBindings final {
private:
    friend class RuntimeResidentAccess;
    friend class PortableScriptAccess;
    std::shared_ptr<const ScriptResidentActivity> activity_;
    std::uint32_t id_ = 0;
};

struct ScriptStackFrame {
    std::string file;
    std::size_t index = 0;
    std::vector<ScriptTag> reserved_commands;
};
struct ScriptStackSnapshot {
    std::vector<ScriptStackFrame> frames;
    std::size_t payload_bytes = 0;
};

// Owning source values for a new registry; no loader body or registration token.
struct ScriptProgramSnapshot {
    std::string name;
    std::vector<ScriptTag> blocks;
    std::map<std::string, std::size_t> labels;
};

// Original project C++ state, not a native memory format or a Lua stack setter.
struct ScriptCheckpointFrame {
    std::string file;
    std::size_t index = 0;
    std::uint64_t program_registration = 0;
    std::int32_t status = 0;
    std::optional<std::uint32_t> deadline;
    std::optional<ScriptSoundWait> sound_wait;
    std::vector<ScriptTag> reserved_commands;
    // Live: total local depth. Caller: depth of the scope created by its call.
    std::size_t variable_depth = 0;
};
struct ScriptCheckpoint {
    static constexpr std::string_view contract_id = "selenis.script-checkpoint/v1";
    static constexpr std::uint32_t current_version = 1;
    std::uint32_t version = current_version;
    bool started = false;
    ScriptCheckpointFrame live;
    std::optional<std::uint32_t> root_clock;
    // Oldest caller first; program blocks/labels and variable banks are excluded.
    std::vector<ScriptCheckpointFrame> callers;
    std::size_t payload_bytes = 0;
    // Includes retained references in status 0/15; never creates or rewinds audio.
    std::vector<ScriptSoundWait> captured_sound_waits() const;
};

// Owned synthetic blocks only; no native script reader, dispatch or host frame.
class ScriptScheduler {
public:
    explicit ScriptScheduler(IdentifierPolicy policy = IdentifierPolicy::strict_utf8);
    static constexpr std::size_t maximum_programs = capacity::programs;
    static constexpr std::size_t maximum_blocks = capacity::blocks;
    static constexpr std::size_t maximum_bytes = capacity::registry_bytes;
    static constexpr std::size_t maximum_id_bytes = 256;
    static constexpr std::size_t maximum_labels = capacity::labels;
    static constexpr std::size_t maximum_label_bytes = 128;
    static constexpr std::size_t maximum_call_depth = 32;
    static constexpr std::size_t maximum_saved_commands = capacity::saved_commands;
    static constexpr std::size_t maximum_saved_bytes = capacity::registry_bytes;
    static constexpr std::size_t maximum_stack_frames = maximum_call_depth + 1;
    static constexpr std::size_t maximum_stack_commands = maximum_saved_commands + CommandQueue::maximum_pending;
    static constexpr std::size_t maximum_stack_bytes = capacity::registry_bytes;
    static constexpr std::size_t maximum_checkpoint_bytes = maximum_stack_bytes;
    static constexpr std::size_t maximum_registry_snapshot_bytes = capacity::registry_bytes + 2 * 1024 * 1024;

    IdentifierPolicy identifier_policy() const noexcept { return identifier_policy_; }
    // Actual owning registry payload, using the same charge as register_program.
    // Pure query; no loader execution, IO, token changes or snapshot allocation.
    std::size_t registry_byte_count() const noexcept { return bytes_; }
    // Stable registry-name order. Accounted bytes match register_program, with
    // the full aggregate preflight before any blocks/labels are copied.
    std::vector<ScriptProgramSnapshot> registered_programs(
        std::size_t maximum_payload = maximum_registry_snapshot_bytes) const;
    // For an isolated replacement registry: assign fresh tokens beyond either
    // lineage before its owner is adopted. No loader/IO or logical hash change.
    // Policy mismatch/token overflow reject without altering either registry.
    void prepare_registry_adoption(const ScriptScheduler& live);
    bool can_swap(const ScriptScheduler& other) const noexcept;
    // Publication only: caller first checks can_swap on the serial owner path.
    // Exchanges all registry/context values, retaining each identifier policy.
    // Both registries receive fresh tokens so neither old checkpoint revives.
    void swap(ScriptScheduler& other) noexcept;
    friend void swap(ScriptScheduler& left, ScriptScheduler& right) noexcept { left.swap(right); }

    // Selected and suspended IDs cannot be replaced. Labels may point at EOF.
    // Payload accounting includes ID, raw blocks, label names and size_t indices.
    void register_program(std::string id, std::vector<ScriptTag> blocks,
                          std::map<std::string, std::size_t> labels = {});
    // Registration preflight for loaders before externally visible Lua effects.
    std::size_t check_program(std::string_view id, const std::vector<ScriptTag>& blocks,
                              const std::map<std::string, std::size_t>& labels = {}) const;
    std::optional<std::size_t> program_size(std::string_view id) const;
    std::optional<ScriptTag> program_block(std::string_view id, std::size_t index) const;
    std::optional<std::size_t> program_label(std::string_view id, std::string_view label) const;
    std::string_view selected_id() const noexcept { return file_; }
    // Owned caller-front-to-back plus live view; includes an unstarted live frame.
    // Preflights logical string bytes/counts before allocating any snapshot copy.
    // A smaller payload budget supports aggregate accounting by the caller.
    ScriptStackSnapshot inspect_stack(const CommandQueue& active,
                                      std::size_t maximum_payload = maximum_stack_bytes) const;
    // Same registry lineage only. Full preflight precedes owning copies.
    ScriptCheckpoint export_checkpoint(const CommandQueue& active, const VariableStore& variables,
                                       std::size_t maximum_payload = maximum_checkpoint_bytes) const;
    // Variables are already restored/staged by the caller and are never changed.
    // Validates registration tokens, all queues, waits, clock and local nesting,
    // then atomically replaces scheduler context and active FIFO. No events/IO.
    void restore_checkpoint(const ScriptCheckpoint& checkpoint, CommandQueue& active,
                            const VariableStore& variables,
                            std::size_t maximum_payload = maximum_checkpoint_bytes);
    // Flat current-position change only: no load, restart or status/queue reset.
    // Both absent is always a noop; otherwise a started, registered target is required.
    void set_position(std::optional<std::string_view> file, std::optional<std::size_t> index);
    std::size_t call_depth() const noexcept { return calls_.size(); }
    // Unknown IDs return false without changing state; success resets the clock.
    // Context-free start/next_block reject any suspended calls.
    bool start(std::string_view id);
    bool restart(std::string_view id, CommandQueue& queue, VariableStore& variables);
    // Started running/UI Stop/terminal15 jump; empty file=current ID, empty label=index0.
    // Unknown file/label returns false without changing any owned/context state.
    bool jump(std::string_view file, std::string_view label, CommandQueue& queue);
    bool call(std::string_view file, std::string_view label, CommandQueue& queue, VariableStore& variables);
    // Event transfers accept owned running/click/timer/sound waits and started
    // terminal15. Calls save the original caller wait before selecting a fresh
    // running target; return restores it without releasing that wait.
    bool event_jump(std::string_view file, std::string_view label, CommandQueue& queue);
    bool event_call(std::string_view file, std::string_view label, CommandQueue& queue, VariableStore& variables);
    // Internal empty caret, never registered as a script resource. Owns one
    // generated command and a fresh local scope; restores caller on empty EOF.
    void enter_event_handler(const ScriptTag& command, CommandQueue& queue, VariableStore& variables,
                             std::optional<std::size_t> fifo_floor_depth = std::nullopt);
    // Empty caller stack selects terminal15 without clearing wait reasons.
    void return_from_call(CommandQueue& queue, VariableStore& variables);
    std::int32_t status() const noexcept { return status_; }
    // Silent ordinary 0/1/3/4/15 enum write; retains wait/clock/context.
    // No-reason 4 remains paused until its actual script owner restores 0.
    // Modal producers keep their ownership guards; no reason is manufactured.
    void set_status(std::int32_t status);
    // Internal view producer/recovery; no wait callbacks or deadline reset.
    std::int32_t enter_hide();
    void restore_hide(std::int32_t previous);
    // Same ordinary wait/caret owner; no parallel queue, clock or checkpoint.
    std::int32_t enter_backlog();
    void restore_backlog(std::int32_t previous);
    // Owned Scene transition over an ordinary running or waiting caret;
    // status 2/4 is backed by the Runtime's actual overlay tween, not a wait.
    void enter_scene_transition(bool decision);
    void finish_scene_transition();
    bool scene_transition_active() const noexcept { return scene_transition_previous_.has_value(); }
    // Original embedding modal lifecycle: retain caret/waits while status9
    // blocks consumption. Only the owning dialog completion restores it.
    void enter_dialog();
    void finish_dialog();
    bool dialog_active() const noexcept { return dialog_previous_.has_value(); }
    void enter_fullscreen_video();
    void finish_fullscreen_video();
    bool fullscreen_video_active() const noexcept { return fullscreen_video_previous_.has_value(); }
    void wait_video(std::string name, std::int32_t input, std::uint32_t now);
    const std::optional<ScriptVideoWait>& video_wait() const noexcept { return video_wait_; }
    std::optional<std::uint32_t> deadline() const noexcept { return deadline_; }
    bool time_wait() const noexcept { return deadline_.has_value() && deadline_kind_ == ScriptDeadlineKind::time; }
    bool has_wait_reasons() const noexcept;
    // Current and suspended Auto deadlines cannot be represented by v1
    // checkpoint/portable frames. Never silently serialize them as time waits.
    void require_serializable_deadlines() const;
    const std::optional<ScriptSoundWait>& sound_wait() const noexcept { return sound_wait_; }
    ScriptTextWait text_wait() const noexcept { return text_wait_; }
    ScriptPosition position() const { return {file_, index_}; }
    bool started() const noexcept { return started_; }

    // Requires start; equal times are allowed, decreasing times are rejected.
    void begin_step(std::uint32_t now, bool decision);
    // Records a frame without releasing waits before admitted key callbacks.
    void record_frame_clock(std::uint32_t now);
    void validate_step_clock(std::uint32_t now) const;
    // Copies before advancing. Null while blocked/unstarted; EOF sets status 15.
    std::optional<ScriptTag> next_block();
    // EOF restores at most 32 callers. Null/status0 with queued commands means
    // the caller must recheck FIFO priority before requesting a program block.
    std::optional<ScriptTag> next_block(CommandQueue& queue, VariableStore& variables);
    // Final expanded tag: time defaults to zero; bounded time/input atoi prefixes.
    // Original metadata/prefix bounds are validated at ingress, not again here.
    // Requires a started/running program; validates and records the same clock.
    // Low32 sum; zero sentinel has no timed expiry. Clock wrap stays unsupported.
    static std::int32_t wait_input(const ScriptTag& tag);
    static std::int32_t wait_scenario(const ScriptTag& tag);
    void wait(const ScriptTag& tag, std::uint32_t now);
    void wait_sound(std::string name, std::uint64_t handle, std::uint32_t now);
    // Native producer: captures this instance and preserves independent timer,
    // text and video reasons. Input1 publishes click wait; other inputs publish4.
    // The three-argument embedding API above retains its legacy contract.
    void wait_sound(std::string name, std::uint64_t handle, std::int32_t input, std::uint32_t now);
    void poll_sound(std::int32_t playing) noexcept;
    // Actual per-caret text reason, retained by Stop and suspended callers.
    // Full text/layout checkpoints remain explicitly unsupported.
    void wait_text(ScriptTextWait reason, std::int32_t input, std::uint32_t now);
    // Internal actual timer producer; retain independent text/sound reasons.
    void wait_timer(std::uint32_t deadline, std::int32_t input, std::uint32_t now);
    // Caller has observed actual selected-text completion. Does not publish a
    // status or manufacture a time reason; existing nonzero deadline wins.
    void arm_automode_wait(std::uint32_t now, std::int32_t duration);
    void clear_unflagged_deadline() noexcept;
    // Internal release cleanup after the synchronous wait-out callback. Clears
    // the live caret's reason fields without overwriting callback-selected status.
    void clear_wait_reasons() noexcept;
    void release_reason_wait() noexcept;
    // Internal Stop producer; status3 retains existing reasons and caret.
    // Confirmation is not a completion reason. Stop checkpoint is excluded.
    void stop();
    void release_stop() noexcept;
    // Explicit debug-skip consumer; only changes status, retaining wait metadata.
    void release_debug_wait() noexcept;
private:
    // Portable restoration validates values against this destination registry;
    // it does not weaken the owner/registration guards of ScriptCheckpoint.
    friend class PortableScriptAccess;
    friend class RuntimeResidentAccess;
    IdentifierPolicy identifier_policy_;
    struct Program {
        std::vector<ScriptTag> blocks;
        std::map<std::string, std::size_t> labels;
        std::size_t bytes = 0;
        std::uint64_t registration = 0;
    };
    struct Target {
        std::string file;
        std::size_t index = 0;
    };
    struct Frame {
        std::string file;
        std::size_t index;
        std::int32_t status;
        std::optional<std::uint32_t> deadline;
        std::optional<ScriptSoundWait> sound_wait;
        CommandQueue queue;
        std::size_t variable_depth;
        ScriptTextWait text_wait = ScriptTextWait::none;
        std::optional<ScriptVideoWait> video_wait;
        ScriptFrameOrigin origin = ScriptFrameOrigin::program;
        std::weak_ptr<const ScriptResidentActivity> resident;
        ScriptDeadlineKind deadline_kind = ScriptDeadlineKind::time;
    };
    std::optional<Target> resolve_target(std::string_view file, std::string_view label) const;
    void select(Target& target) noexcept;
    void require_running() const;
    void require_no_dialog() const;
    void check_scopes(const VariableStore& variables) const;
    void save_caller(const CommandQueue& queue, VariableStore& variables);
    void check_clock(std::uint32_t now) const;
    std::map<std::string, Program, std::less<>> programs_;
    std::size_t bytes_ = 0;
    // Monotonic within this registry lineage; replacing even identical data changes it.
    std::uint64_t last_registration_ = 0;
    std::vector<Frame> calls_;
    std::size_t saved_commands_ = 0, saved_bytes_ = 0;
    std::string file_;
    std::size_t index_ = 0;
    std::int32_t status_ = 0;
    std::optional<std::uint32_t> deadline_;
    ScriptDeadlineKind deadline_kind_ = ScriptDeadlineKind::time;
    std::optional<ScriptSoundWait> sound_wait_;
    ScriptTextWait text_wait_ = ScriptTextWait::none;
    std::optional<ScriptVideoWait> video_wait_;
    // Root clock is deliberately not saved/restored in call frames.
    std::optional<std::uint32_t> now_;
    bool started_ = false;
    ScriptFrameOrigin origin_ = ScriptFrameOrigin::program;
    std::weak_ptr<const ScriptResidentActivity> resident_;
    std::optional<std::int32_t> scene_transition_previous_;
    std::optional<std::int32_t> dialog_previous_;
    std::optional<std::int32_t> fullscreen_video_previous_;
};
}
