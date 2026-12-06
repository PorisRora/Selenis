// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/command_policy.hpp"
#include "selenis/scripts.hpp"
#include "script_text.hpp"
#include <algorithm>
#include <exception>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace selenis {
static_assert(std::is_nothrow_move_assignable_v<CommandQueue>,
              "script restoration requires nonthrowing queue move assignment");
static_assert(std::is_nothrow_move_assignable_v<ScriptScheduler>,
              "checkpoint publication requires nonthrowing scheduler move assignment");
namespace {
void validate_id(std::string_view id) {
    if (id.empty() || id.size() > ScriptScheduler::maximum_id_bytes)
        throw std::invalid_argument("script program ID must be 1..256 printable ASCII bytes");
    for (const auto byte : id) {
        const auto value = static_cast<unsigned char>(byte);
        if (value < 0x20 || value > 0x7e)
            throw std::invalid_argument("script program ID must be printable ASCII");
    }
}

void validate_label(std::string_view label, IdentifierPolicy policy) {
    if (label.empty() || label.size() > ScriptScheduler::maximum_label_bytes)
        throw std::invalid_argument("script label must be 1..128 bytes");
    if (!detail::valid_script_name(label, policy))
        throw std::invalid_argument("script label violates the selected identifier policy");
}

std::int32_t wait_decimal(std::string_view text) {
    std::size_t i = 0;
    const auto whitespace = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
    };
    while (i < text.size() && whitespace(text[i])) ++i;
    bool negative = false;
    if (i < text.size() && (text[i] == '+' || text[i] == '-')) negative = text[i++] == '-';
    const std::uint32_t limit = negative ? 2147483648u : 2147483647u;
    std::uint32_t value = 0;
    // The native producer calls atoi on a C string. Overflow is outside our
    // contract; prefix parsing, ASCII whitespace and NUL termination are not.
    while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
        const auto digit = static_cast<std::uint32_t>(text[i++] - '0');
        if (value > (limit - digit) / 10)
            throw std::invalid_argument("wait decimal prefix exceeds signed int32 range");
        value = value * 10 + digit;
    }
    if (!negative) return static_cast<std::int32_t>(value);
    if (value == 2147483648u) return std::numeric_limits<std::int32_t>::min();
    return -static_cast<std::int32_t>(value);
}

void check_checkpoint_wait(std::int32_t status, const std::optional<std::uint32_t>& deadline,
                           const std::optional<ScriptSoundWait>& sound,
                           const std::optional<std::uint32_t>& clock) {
    if (deadline && sound)
        throw std::invalid_argument("script checkpoint has conflicting wait producers");
    if (status != 0 && status != 3 && status != 15 && !(status == 1 && deadline)
        && !(status == 4 && (deadline || sound)))
        throw std::invalid_argument("script checkpoint status requires a supported wait producer");
    if ((deadline || sound) && !clock)
        throw std::invalid_argument("script checkpoint wait requires a root clock");
    if (sound) {
        validate_id(sound->name);
        if (!sound->handle)
            throw std::invalid_argument("script checkpoint sound requires a nonzero captured handle");
    }
}

void check_checkpoint_live(bool started, std::string_view file, std::size_t index,
                           std::int32_t status, const std::optional<std::uint32_t>& deadline,
                           const std::optional<ScriptSoundWait>& sound,
                           const std::optional<std::uint32_t>& clock, std::size_t callers) {
    if (started) validate_id(file);
    else if (!file.empty() || index || status || deadline || sound || clock || callers)
        throw std::invalid_argument("unstarted script checkpoint must have an empty initial context");
}

template<class Frames>
void check_checkpoint_depths(const Frames& callers, std::size_t live_depth, const VariableStore& variables) {
    if (callers.size() > ScriptScheduler::maximum_call_depth)
        throw std::length_error("script checkpoint exceeds 32 callers");
    if (live_depth > VariableStore::maximum_scopes || live_depth != variables.scope_depth())
        throw std::invalid_argument("script checkpoint live local depth differs from staged variables");
    std::size_t previous = 0;
    for (std::size_t i = 0; i < callers.size(); ++i) {
        const auto depth = callers[i].variable_depth;
        if (!depth || depth > VariableStore::maximum_scopes || (i && depth != previous + 1))
            throw std::invalid_argument("script checkpoint caller local depths are not consecutive");
        previous = depth;
    }
    if (!callers.empty() && previous != live_depth)
        throw std::invalid_argument("script checkpoint caller nesting differs from staged local depth");
}

// Like inspect_stack, count and validate the entire payload before owning copies.
struct CheckpointPreflight {
    explicit CheckpointPreflight(std::size_t maximum) : limit(maximum) {
        if (limit > ScriptScheduler::maximum_checkpoint_bytes)
            throw std::invalid_argument("script checkpoint payload budget exceeds 16 MiB");
    }
    void add_bytes(std::size_t bytes) {
        if (bytes > limit - payload)
            throw std::length_error("script checkpoint exceeds requested payload budget");
        payload += bytes;
    }
    template<class Tags>
    void frame(std::string_view file, std::int32_t status,
               const std::optional<std::uint32_t>& deadline, const std::optional<ScriptSoundWait>& sound,
               const std::optional<std::uint32_t>& clock, const Tags& tags, bool caller) {
        check_checkpoint_wait(status, deadline, sound, clock);
        add_bytes(file.size());
        if (sound) add_bytes(sound->name.size());
        if (tags.size() > CommandQueue::maximum_pending)
            throw std::length_error("script checkpoint queue exceeds 1024 commands");
        if (tags.size() > ScriptScheduler::maximum_stack_commands - commands)
            throw std::length_error("script checkpoint exceeds 5120 commands");
        commands += tags.size();
        std::size_t bytes = 0;
        for (const auto& tag : tags) {
            const auto size = validate_tag(tag);
            if (size > CommandQueue::maximum_bytes - bytes)
                throw std::length_error("script checkpoint queue exceeds 4 MiB");
            bytes += size;
            add_bytes(size);
        }
        if (caller) {
            if (tags.size() > ScriptScheduler::maximum_saved_commands - saved_commands
                || bytes > ScriptScheduler::maximum_saved_bytes - saved_bytes)
                throw std::length_error("script checkpoint suspended queues exceed aggregate budget");
            saved_commands += tags.size();
            saved_bytes += bytes;
        }
    }
    std::size_t limit, payload = 0, commands = 0, saved_commands = 0, saved_bytes = 0;
};
}

std::vector<ScriptSoundWait> ScriptCheckpoint::captured_sound_waits() const {
    if (version != current_version)
        throw std::invalid_argument("unsupported project script checkpoint version");
    if (callers.size() > ScriptScheduler::maximum_call_depth)
        throw std::length_error("script checkpoint exceeds 32 callers");
    for (const auto& frame : callers)
        check_checkpoint_wait(frame.status, frame.deadline, frame.sound_wait, root_clock);
    check_checkpoint_wait(live.status, live.deadline, live.sound_wait, root_clock);
    std::vector<ScriptSoundWait> result;
    result.reserve(callers.size() + 1);
    for (const auto& frame : callers)
        if (frame.sound_wait) result.push_back(*frame.sound_wait);
    if (live.sound_wait) result.push_back(*live.sound_wait);
    return result;
}

ScriptScheduler::ScriptScheduler(IdentifierPolicy policy)
    : identifier_policy_(detail::checked_identifier_policy(policy)) {}

std::vector<ScriptProgramSnapshot> ScriptScheduler::registered_programs(std::size_t maximum_payload) const {
    if (maximum_payload > maximum_registry_snapshot_bytes)
        throw std::invalid_argument("script registry snapshot payload budget exceeds 18 MiB");
    if (bytes_ > maximum_payload)
        throw std::length_error("script registry snapshot exceeds requested payload budget");
    std::vector<ScriptProgramSnapshot> result;
    result.reserve(programs_.size());
    for (const auto& program : programs_)
        result.push_back({program.first, program.second.blocks, program.second.labels});
    return result;
}

void ScriptScheduler::prepare_registry_adoption(const ScriptScheduler& live) {
    if (this == &live)
        throw std::logic_error("script registry adoption requires an isolated candidate");
    if (identifier_policy_ != live.identifier_policy_)
        throw std::invalid_argument("script registry adoption identifier policies differ");
    auto token = std::max(last_registration_, live.last_registration_);
    if (programs_.size() > std::numeric_limits<std::uint64_t>::max() - token)
        throw std::length_error("script registry adoption registration tokens exhausted");
    for (auto& program : programs_) program.second.registration = ++token;
    last_registration_ = token;
}
bool ScriptScheduler::can_swap(const ScriptScheduler& other) const noexcept {
    if (identifier_policy_ != other.identifier_policy_) return false;
    if (this == &other) return true;
    const auto available = std::numeric_limits<std::uint64_t>::max()
        - std::max(last_registration_, other.last_registration_);
    return programs_.size() <= available && other.programs_.size() <= available - programs_.size();
}
void ScriptScheduler::swap(ScriptScheduler& other) noexcept {
    if (!can_swap(other)) std::terminate();
    if (this == &other) return;
    auto token = std::max(last_registration_, other.last_registration_);
    for (auto& program : programs_) program.second.registration = ++token;
    for (auto& program : other.programs_) program.second.registration = ++token;
    last_registration_ = other.last_registration_ = token;
    using std::swap;
    programs_.swap(other.programs_);
    swap(bytes_, other.bytes_);
    swap(last_registration_, other.last_registration_);
    calls_.swap(other.calls_);
    swap(saved_commands_, other.saved_commands_);
    swap(saved_bytes_, other.saved_bytes_);
    file_.swap(other.file_);
    swap(index_, other.index_);
    swap(status_, other.status_);
    swap(deadline_, other.deadline_);
    swap(deadline_kind_, other.deadline_kind_);
    swap(sound_wait_, other.sound_wait_);
    swap(text_wait_, other.text_wait_);
    swap(video_wait_, other.video_wait_);
    swap(now_, other.now_);
    swap(started_, other.started_);
    swap(origin_, other.origin_);
    resident_.swap(other.resident_);
    swap(scene_transition_previous_, other.scene_transition_previous_);
    swap(dialog_previous_, other.dialog_previous_);
    swap(fullscreen_video_previous_, other.fullscreen_video_previous_);
}

std::size_t ScriptScheduler::check_program(std::string_view id, const std::vector<ScriptTag>& blocks,
                                         const std::map<std::string, std::size_t>& labels) const {
    validate_id(id);
    if (last_registration_ == std::numeric_limits<std::uint64_t>::max())
        throw std::length_error("script program registration tokens exhausted");
    if (blocks.size() > maximum_blocks)
        throw std::length_error("script program exceeds the block budget");
    if (labels.size() > maximum_labels)
        throw std::length_error("script program exceeds the label budget");
    if (started_ && id == file_)
        throw std::logic_error("cannot replace selected script program");
    for (const auto& frame : calls_)
        if (id == frame.file) throw std::logic_error("cannot replace suspended script program");
    std::size_t size = id.size();
    for (const auto& block : blocks) {
        const auto block_size = validate_tag(block);
        if (block_size > maximum_bytes - size)
            throw std::length_error("script program exceeds 16 MiB byte budget");
        size += block_size;
    }
    for (const auto& label : labels) {
        validate_label(label.first, identifier_policy_);
        if (label.second > blocks.size())
            throw std::invalid_argument("script label index exceeds block count");
        const auto label_size = label.first.size() + sizeof(std::size_t);
        if (label_size > maximum_bytes - size)
            throw std::length_error("script program labels exceed 16 MiB byte budget");
        size += label_size;
    }
    const auto old = programs_.find(id);
    if (old == programs_.end() && programs_.size() == maximum_programs)
        throw std::length_error("script registry exceeds 64 programs");
    const auto remaining = bytes_ - (old == programs_.end() ? 0 : old->second.bytes);
    if (size > maximum_bytes - remaining)
        throw std::length_error("script registry exceeds 16 MiB byte budget");
    return size;
}

void ScriptScheduler::register_program(std::string id, std::vector<ScriptTag> blocks,
                                       std::map<std::string, std::size_t> labels) {
    const auto size = check_program(id, blocks, labels);
    const auto old = programs_.find(id);
    const auto remaining = bytes_ - (old == programs_.end() ? 0 : old->second.bytes);
    if (old == programs_.end()) {
        programs_.emplace(std::move(id), Program{std::move(blocks), std::move(labels), size, last_registration_ + 1});
    } else {
        old->second.blocks.swap(blocks);
        old->second.labels.swap(labels);
        old->second.bytes = size;
        old->second.registration = last_registration_ + 1;
    }
    bytes_ = remaining + size;
    ++last_registration_;
}

std::optional<std::size_t> ScriptScheduler::program_size(std::string_view id) const {
    const auto program = programs_.find(id);
    if (program == programs_.end()) return std::nullopt;
    return program->second.blocks.size();
}

std::optional<ScriptTag> ScriptScheduler::program_block(std::string_view id, std::size_t index) const {
    const auto program = programs_.find(id);
    if (program == programs_.end() || index >= program->second.blocks.size()) return std::nullopt;
    return program->second.blocks[index];
}
std::optional<std::size_t> ScriptScheduler::program_label(std::string_view id, std::string_view label) const {
    const auto program = programs_.find(id);
    if (program == programs_.end()) return std::nullopt;
    const auto found = program->second.labels.find(std::string(label));
    return found == program->second.labels.end() ? std::nullopt : std::optional<std::size_t>(found->second);
}

ScriptStackSnapshot ScriptScheduler::inspect_stack(const CommandQueue& active, std::size_t maximum_payload) const {
    if (maximum_payload > maximum_stack_bytes)
        throw std::invalid_argument("script stack snapshot payload budget exceeds 16 MiB");
    if (calls_.size() >= maximum_stack_frames)
        throw std::length_error("script stack snapshot exceeds 33 frames");
    std::size_t payload = 0, commands = 0;
    const auto preflight = [&](std::string_view file, const CommandQueue& queue) {
        if (file.size() > maximum_payload - payload)
            throw std::length_error("script stack snapshot exceeds requested payload budget");
        payload += file.size();
        if (queue.size() > maximum_stack_commands - commands)
            throw std::length_error("script stack snapshot exceeds 5120 commands");
        commands += queue.size();
        for (const auto& tag : queue.tags_) {
            const auto bytes = validate_tag(tag);
            if (bytes > maximum_payload - payload)
                throw std::length_error("script stack snapshot exceeds requested payload budget");
            payload += bytes;
        }
    };
    for (const auto& frame : calls_) preflight(frame.file, frame.queue);
    preflight(file_, active);

    ScriptStackSnapshot result;
    result.frames.reserve(calls_.size() + 1);
    for (const auto& frame : calls_)
        result.frames.push_back({frame.file, frame.index, frame.queue.snapshot()});
    result.frames.push_back({file_, index_, active.snapshot()});
    result.payload_bytes = payload;
    return result;
}

ScriptCheckpoint ScriptScheduler::export_checkpoint(const CommandQueue& active, const VariableStore& variables,
                                                     std::size_t maximum_payload) const {
    require_no_dialog();
    require_serializable_deadlines();
    if (scene_transition_previous_)
        throw std::logic_error("Scene transition checkpoint is unsupported");
    if ((started_ && file_.empty()) || std::any_of(calls_.begin(), calls_.end(),
            [](const Frame& frame) { return frame.file.empty(); }))
        throw std::logic_error("transient event frame checkpoint is unsupported");
    if (text_wait_ != ScriptTextWait::none)
        throw std::logic_error("text wait continuation checkpoint is unsupported");
    if (video_wait_ || std::any_of(calls_.begin(), calls_.end(), [](const Frame& frame) { return bool(frame.video_wait); }))
        throw std::logic_error("video wait continuation checkpoint is unsupported");
    for (const auto& frame : calls_)
        if (frame.text_wait != ScriptTextWait::none)
            throw std::logic_error("suspended text wait checkpoint is unsupported");
    if (status_ == 3) throw std::logic_error("Stop continuation checkpoint is unsupported");
    for (const auto& frame : calls_)
        if (frame.status == 3) throw std::logic_error("suspended Stop checkpoint is unsupported");
    CheckpointPreflight preflight(maximum_payload);
    check_checkpoint_depths(calls_, variables.scope_depth(), variables);
    check_checkpoint_live(started_, file_, index_, status_, deadline_, sound_wait_, now_, calls_.size());
    const auto check_target = [&](std::string_view file, std::size_t index) {
        validate_id(file);
        const auto program = programs_.find(file);
        if (program == programs_.end())
            throw std::invalid_argument("script checkpoint target is not registered");
        if (index > program->second.blocks.size())
            throw std::out_of_range("script checkpoint index exceeds registered block count");
    };
    for (const auto& frame : calls_) {
        check_target(frame.file, frame.index);
        preflight.frame(frame.file, frame.status, frame.deadline, frame.sound_wait, now_, frame.queue.tags_, true);
    }
    if (started_) check_target(file_, index_);
    preflight.frame(file_, status_, deadline_, sound_wait_, now_, active.tags_, false);

    ScriptCheckpoint result;
    result.started = started_;
    result.root_clock = now_;
    result.payload_bytes = preflight.payload;
    result.callers.reserve(calls_.size());
    for (const auto& frame : calls_) {
        result.callers.push_back({frame.file, frame.index, programs_.at(frame.file).registration,
                                  frame.status, frame.deadline, frame.sound_wait,
                                  frame.queue.snapshot(), frame.variable_depth});
    }
    result.live = {file_, index_, started_ ? programs_.at(file_).registration : 0,
                   status_, deadline_, sound_wait_, active.snapshot(), variables.scope_depth()};
    return result;
}

void ScriptScheduler::restore_checkpoint(const ScriptCheckpoint& checkpoint, CommandQueue& active,
                                        const VariableStore& variables, std::size_t maximum_payload) {
    require_no_dialog();
    if (scene_transition_previous_)
        throw std::logic_error("active Scene transition owns script state");
    if (checkpoint.live.status == 3) throw std::invalid_argument("Stop checkpoint restoration is unsupported");
    for (const auto& frame : checkpoint.callers)
        if (frame.status == 3) throw std::invalid_argument("suspended Stop checkpoint restoration is unsupported");
    CheckpointPreflight preflight(maximum_payload);
    if (checkpoint.version != ScriptCheckpoint::current_version)
        throw std::invalid_argument("unsupported project script checkpoint version");
    check_checkpoint_depths(checkpoint.callers, checkpoint.live.variable_depth, variables);
    const auto& live = checkpoint.live;
    check_checkpoint_live(checkpoint.started, live.file, live.index, live.status,
                           live.deadline, live.sound_wait, checkpoint.root_clock, checkpoint.callers.size());
    const auto check_target = [&](const ScriptCheckpointFrame& frame) {
        validate_id(frame.file);
        const auto program = programs_.find(frame.file);
        if (program == programs_.end())
            throw std::invalid_argument("script checkpoint target is not registered");
        if (!frame.program_registration || frame.program_registration != program->second.registration)
            throw std::invalid_argument("script checkpoint target registration has changed");
        if (frame.index > program->second.blocks.size())
            throw std::out_of_range("script checkpoint index exceeds registered block count");
    };
    for (const auto& frame : checkpoint.callers) {
        check_target(frame);
        preflight.frame(frame.file, frame.status, frame.deadline, frame.sound_wait, checkpoint.root_clock,
                         frame.reserved_commands, true);
    }
    if (checkpoint.started) check_target(live);
    else if (live.program_registration)
        throw std::invalid_argument("unstarted script checkpoint cannot name a program registration");
    preflight.frame(live.file, live.status, live.deadline, live.sound_wait, checkpoint.root_clock,
                     live.reserved_commands, false);
    if (checkpoint.payload_bytes != preflight.payload)
        throw std::invalid_argument("script checkpoint payload accounting differs from its contents");

    // All referenced state is valid. Allocation failures during staging still
    // leave both destination objects and the caller-owned variables untouched.
    ScriptScheduler staged(*this);
    CommandQueue staged_active;
    for (const auto& tag : live.reserved_commands) staged_active.push(tag);
    staged.calls_.clear();
    staged.calls_.reserve(checkpoint.callers.size());
    for (const auto& frame : checkpoint.callers) {
        CommandQueue queue;
        for (const auto& tag : frame.reserved_commands) queue.push(tag);
        staged.calls_.push_back({frame.file, frame.index, frame.status, frame.deadline, frame.sound_wait,
                                 std::move(queue), frame.variable_depth, ScriptTextWait::none, {}});
    }
    staged.saved_commands_ = preflight.saved_commands;
    staged.saved_bytes_ = preflight.saved_bytes;
    staged.file_ = live.file;
    staged.index_ = live.index;
    staged.origin_ = ScriptFrameOrigin::program;
    staged.resident_.reset();
    staged.status_ = live.status;
    staged.deadline_ = live.deadline;
    staged.deadline_kind_ = ScriptDeadlineKind::time;
    staged.sound_wait_ = live.sound_wait;
    staged.text_wait_ = ScriptTextWait::none;
    staged.video_wait_.reset();
    staged.now_ = checkpoint.root_clock;
    staged.started_ = checkpoint.started;
    *this = std::move(staged);
    active = std::move(staged_active);
}

void ScriptScheduler::set_position(std::optional<std::string_view> file, std::optional<std::size_t> index) {
    if (!file && !index) return;
    require_no_dialog();
    if (scene_transition_previous_)
        throw std::logic_error("active Scene transition owns script position");
    if (!started_) throw std::logic_error("script position change requires a started program");
    if (file) validate_id(*file);
    const auto target_file = file ? *file : std::string_view(file_);
    const auto program = programs_.find(target_file);
    if (program == programs_.end()) throw std::invalid_argument("script position target is not registered");
    const auto target_index = index.value_or(index_);
    if (target_index > program->second.blocks.size())
        throw std::out_of_range("script position index exceeds block count");
    Target target{program->first, target_index};
    file_.swap(target.file);
    index_ = target.index;
    origin_ = ScriptFrameOrigin::program;
    resident_.reset();
}

void ScriptScheduler::set_status(std::int32_t status) {
    require_no_dialog();
    if (scene_transition_previous_)
        throw std::logic_error("active Scene transition owns script status");
    if (!started_) throw std::logic_error("script status change requires a started program");
    // The Lua wrapper writes an enum independently of the native wait fields.
    // Ordinary scripts also use 4 for their own asynchronous Surface gate and
    // restore 0 from EnterFrame. A direct write creates no timer or completion.
    if (status != 0 && status != 1 && status != 3 && status != 4 && status != 15)
        throw std::invalid_argument("direct script status supports ordinary 0/1/3/4/15");
    status_ = status;
}

std::int32_t ScriptScheduler::enter_hide() {
    require_no_dialog();
    if (scene_transition_previous_)
        throw std::logic_error("hide during a Scene transition is unsupported");
    if (!started_ || (status_ != 0 && status_ != 1 && status_ != 3 && status_ != 4))
        throw std::logic_error("hide producer requires an owned ordinary script state");
    const auto previous = status_;
    status_ = 5;
    return previous;
}
void ScriptScheduler::restore_hide(std::int32_t previous) {
    if (!started_ || status_ != 5 || (previous != 0 && previous != 1 && previous != 3 && previous != 4))
        throw std::logic_error("hide recovery requires its active owned view state");
    status_ = previous;
    resident_.reset();
}
std::int32_t ScriptScheduler::enter_backlog() {
    require_no_dialog();
    if (scene_transition_previous_ || !started_ || (status_!=0 && status_!=1 && status_!=3 && status_!=4))
        throw std::logic_error("backlog producer requires an owned ordinary script state");
    const auto previous=status_; status_=6; return previous;
}
void ScriptScheduler::restore_backlog(std::int32_t previous) {
    if (!started_ || status_!=6 || (previous!=0 && previous!=1 && previous!=3 && previous!=4))
        throw std::logic_error("backlog recovery requires its active owned view state");
    status_=previous;
    resident_.reset();
}
void ScriptScheduler::enter_scene_transition(bool decision) {
    require_no_dialog();
    if (scene_transition_previous_)
        throw std::logic_error("nested Scene transition is unsupported");
    if (!started_ || (status_ != 0 && status_ != 1 && status_ != 3 && status_ != 4))
        throw std::logic_error("Scene transition requires an owned ordinary script state");
    scene_transition_previous_ = status_;
    status_ = decision ? 2 : 4;
}
void ScriptScheduler::finish_scene_transition() {
    if (!started_ || !scene_transition_previous_ || (status_ != 2 && status_ != 4))
        throw std::logic_error("Scene transition recovery requires its owned state");
    status_ = *scene_transition_previous_;
    scene_transition_previous_.reset();
}

void ScriptScheduler::require_no_dialog() const {
    if (dialog_previous_) throw std::logic_error("active modal dialog owns script state");
    if (fullscreen_video_previous_) throw std::logic_error("active fullscreen video owns script state");
}
void ScriptScheduler::enter_dialog() {
    require_no_dialog();
    if (scene_transition_previous_ || !started_
        || (status_ != 0 && status_ != 1 && status_ != 3 && status_ != 4))
        throw std::logic_error("modal dialog requires an owned ordinary script state");
    dialog_previous_ = status_;
    status_ = 9;
}
void ScriptScheduler::finish_dialog() {
    if (!dialog_previous_ || status_ != 9)
        throw std::logic_error("modal completion requires its owned pending state");
    status_ = *dialog_previous_;
    dialog_previous_.reset();
}
void ScriptScheduler::enter_fullscreen_video() {
    require_no_dialog();
    if (scene_transition_previous_ || !started_
        || (status_ != 0 && status_ != 1 && status_ != 3 && status_ != 4))
        throw std::logic_error("fullscreen video requires an owned ordinary script state");
    fullscreen_video_previous_ = status_;
    status_ = 7;
}
void ScriptScheduler::finish_fullscreen_video() {
    if (!fullscreen_video_previous_ || status_ != 7)
        throw std::logic_error("fullscreen video completion requires its owned pending state");
    status_ = *fullscreen_video_previous_;
    fullscreen_video_previous_.reset();
}
void ScriptScheduler::wait_video(std::string name, std::int32_t input, std::uint32_t now) {
    require_no_dialog();
    if (scene_transition_previous_ || !started_
        || (status_ != 0 && status_ != 1 && status_ != 3 && status_ != 4))
        throw std::logic_error("video wait requires a started supported caret");
    validate_id(name); check_clock(now);
    video_wait_ = ScriptVideoWait{std::move(name)};
    now_ = now;
    status_ = input == 1 ? 1 : 4;
}

std::optional<ScriptScheduler::Target> ScriptScheduler::resolve_target(std::string_view file,
                                                                    std::string_view label) const {
    const auto program = programs_.find(file.empty() ? std::string_view(file_) : file);
    if (program == programs_.end()) return std::nullopt;
    std::size_t index = 0;
    if (!label.empty()) {
        if (label.size() > maximum_label_bytes) return std::nullopt;
        const auto selected = program->second.labels.find(std::string(label));
        if (selected == program->second.labels.end()) return std::nullopt;
        index = selected->second;
    }
    return Target{program->first, index};
}

void ScriptScheduler::select(Target& target) noexcept {
    file_.swap(target.file);
    index_ = target.index;
    status_ = 0;
    deadline_.reset();
    deadline_kind_ = ScriptDeadlineKind::time;
    sound_wait_.reset();
    video_wait_.reset();
    text_wait_ = ScriptTextWait::none;
    started_ = true;
    origin_ = ScriptFrameOrigin::program;
    resident_.reset();
}

void ScriptScheduler::require_running() const {
    if (!started_ || status_ != 0)
        throw std::logic_error("script control flow requires a started running program");
}

void ScriptScheduler::check_scopes(const VariableStore& variables) const {
    if (!calls_.empty() && variables.scope_depth() != calls_.back().variable_depth)
        throw std::logic_error("managed script call variable depth mismatch");
}

bool ScriptScheduler::start(std::string_view id) {
    require_no_dialog();
    if (scene_transition_previous_)
        throw std::logic_error("active Scene transition owns script selection");
    if (!calls_.empty()) throw std::logic_error("start with suspended calls requires context restart");
    const auto program = programs_.find(id);
    if (program == programs_.end()) return false;
    Target selected{program->first, 0};
    select(selected);
    now_.reset();
    return true;
}

bool ScriptScheduler::restart(std::string_view id, CommandQueue& queue, VariableStore& variables) {
    require_no_dialog();
    if (scene_transition_previous_)
        throw std::logic_error("active Scene transition owns script selection");
    const auto program = programs_.find(id);
    if (program == programs_.end()) return false;
    check_scopes(variables);
    Target selected{program->first, 0};
    while (!calls_.empty()) {
        variables.pop_scope();
        calls_.pop_back();
    }
    saved_commands_ = 0;
    saved_bytes_ = 0;
    queue.clear();
    select(selected);
    now_.reset();
    return true;
}

bool ScriptScheduler::jump(std::string_view file, std::string_view label, CommandQueue& queue) {
    // UI Stop and a started root return retain the live caret for a
    // synchronous jump. Selection preserves its root clock and callers.
    if (status_ != 3 && !(started_ && status_ == 15)) require_running();
    return event_jump(file, label, queue);
}

bool ScriptScheduler::event_jump(std::string_view file, std::string_view label, CommandQueue& queue) {
    require_no_dialog();
    if (scene_transition_previous_)
        throw std::logic_error("event transfer during a Scene transition is unsupported");
    if (!started_ || (status_ != 0 && status_ != 1 && status_ != 3 && status_ != 4 && status_ != 5 && status_ != 15))
        throw std::logic_error("event script transfer requires a started owned running or waiting context");
    auto target = resolve_target(file, label);
    if (!target) return false;
    select(*target);
    queue.clear();
    return true;
}

bool ScriptScheduler::call(std::string_view file, std::string_view label,
                          CommandQueue& queue, VariableStore& variables) {
    // A direct Lua menu call may suspend an ordinary click/timer/sound
    // wait. Keep its exact caller state; selection must not release the wait.
    // The shared transfer still enforces dialog/video/Scene ownership.
    if (status_ != 1 && status_ != 3 && status_ != 4 && !(started_ && status_ == 15))
        require_running();
    return event_call(file, label, queue, variables);
}

bool ScriptScheduler::event_call(std::string_view file, std::string_view label,
                                CommandQueue& queue, VariableStore& variables) {
    require_no_dialog();
    if (scene_transition_previous_)
        throw std::logic_error("event transfer during a Scene transition is unsupported");
    if (!started_ || (status_ != 0 && status_ != 1 && status_ != 3 && status_ != 4 && status_ != 5 && status_ != 6 && status_ != 15))
        throw std::logic_error("event script transfer requires a started owned running or waiting context");
    check_scopes(variables);
    auto target = resolve_target(file, label);
    if (!target) return false;
    save_caller(queue, variables);
    select(*target);
    queue.clear();
    return true;
}

void ScriptScheduler::save_caller(const CommandQueue& queue, VariableStore& variables) {
    check_scopes(variables);
    if (calls_.size() == maximum_call_depth)
        throw std::length_error("script call depth exceeds 32");
    if (queue.size() > maximum_saved_commands - saved_commands_
        || queue.byte_count() > maximum_saved_bytes - saved_bytes_)
        throw std::length_error("suspended script queues exceed aggregate project budget");
    Frame saved{file_, index_, status_, deadline_, sound_wait_, queue, variables.scope_depth() + 1, text_wait_, video_wait_, origin_, resident_, deadline_kind_};
    calls_.reserve(maximum_call_depth);
    calls_.push_back(std::move(saved));
    // Scope allocation is the last potentially throwing operation before commit.
    try { variables.push_scope(); }
    catch (...) { calls_.pop_back(); throw; }
    saved_commands_ += queue.size();
    saved_bytes_ += queue.byte_count();
}

void ScriptScheduler::enter_event_handler(const ScriptTag& command, CommandQueue& queue, VariableStore& variables,
                                          std::optional<std::size_t> fifo_floor_depth) {
    require_no_dialog();
    if (scene_transition_previous_)
        throw std::logic_error("event transfer during a Scene transition is unsupported");
    if (!started_ || (status_ != 0 && status_ != 1 && status_ != 3 && status_ != 4 && status_ != 5 && status_ != 6 && status_ != 15))
        throw std::logic_error("handler event requires a started owned running or waiting context");
    if (!command.event_handler_command)
        throw std::invalid_argument("handler event requires a generated event command");
    if (fifo_floor_depth && *fifo_floor_depth > 0 && *fifo_floor_depth <= calls_.size()
        && origin_ == ScriptFrameOrigin::event_handler && status_ == 0) {
        check_scopes(variables);
        if (calls_.size() == maximum_call_depth)
            throw std::length_error("script call depth exceeds 32");
        CommandQueue staged;
        staged.push(command);
        if (staged.size() > maximum_saved_commands - saved_commands_
            || staged.byte_count() > maximum_saved_bytes - saved_bytes_)
            throw std::length_error("suspended script queues exceed aggregate project budget");
        const auto insert_at = *fifo_floor_depth;
        const auto count = staged.size();
        const auto bytes = staged.byte_count();
        const auto depth = calls_[insert_at - 1].variable_depth + 1;
        Frame queued{"", 0, 0, std::nullopt, std::nullopt, std::move(staged), depth,
                     ScriptTextWait::none, std::nullopt, ScriptFrameOrigin::event_handler, {}};
        calls_.reserve(maximum_call_depth);
        variables.push_scope();
        try {
            calls_.insert(calls_.begin() + static_cast<std::ptrdiff_t>(insert_at), std::move(queued));
        } catch (...) {
            variables.pop_scope();
            throw;
        }
        for (std::size_t i = insert_at + 1; i < calls_.size(); ++i)
            ++calls_[i].variable_depth;
        saved_commands_ += count;
        saved_bytes_ += bytes;
        return;
    }
    CommandQueue staged;
    staged.push(command);
    Target empty{"", 0};
    save_caller(queue, variables);
    select(empty);
    origin_ = ScriptFrameOrigin::event_handler;
    queue = std::move(staged);
}

void ScriptScheduler::return_from_call(CommandQueue& queue, VariableStore& variables) {
    require_no_dialog();
    if (scene_transition_previous_)
        throw std::logic_error("return during a Scene transition is unsupported");
    check_scopes(variables);
    if (calls_.empty()) {
        // Root return selects terminal status, not the ordinary wait release.
        status_ = 15;
        return;
    }
    auto& frame = calls_.back();
    const auto count = frame.queue.size();
    const auto bytes = frame.queue.byte_count();
    variables.pop_scope();
    queue = std::move(frame.queue);
    file_.swap(frame.file);
    index_ = frame.index;
    status_ = frame.status;
    deadline_ = frame.deadline;
    deadline_kind_ = frame.deadline_kind;
    sound_wait_ = std::move(frame.sound_wait);
    video_wait_ = std::move(frame.video_wait);
    text_wait_ = frame.text_wait;
    origin_ = frame.origin;
    resident_ = std::move(frame.resident);
    saved_commands_ -= count;
    saved_bytes_ -= bytes;
    calls_.pop_back();
}

void ScriptScheduler::check_clock(std::uint32_t now) const {
    if (now_ && now < *now_)
        throw std::invalid_argument("script clock cannot decrease within a started program");
}

void ScriptScheduler::begin_step(std::uint32_t now, bool decision) {
    record_frame_clock(now);
    if (scene_transition_previous_ || dialog_previous_ || fullscreen_video_previous_) return;
    if ((status_ == 1 && decision)
        || ((status_ == 1 || status_ == 4) && deadline_ && *deadline_ != 0 && now > *deadline_)) {
        status_ = 0;
        deadline_.reset();
        deadline_kind_ = ScriptDeadlineKind::time;
        sound_wait_.reset();
        video_wait_.reset();
        text_wait_ = ScriptTextWait::none;
    }
}
void ScriptScheduler::record_frame_clock(std::uint32_t now) {
    validate_step_clock(now);
    now_ = now;
}
void ScriptScheduler::validate_step_clock(std::uint32_t now) const {
    if (!started_) throw std::logic_error("script step requires a started program");
    check_clock(now);
}

std::optional<ScriptTag> ScriptScheduler::next_block() {
    if (!calls_.empty()) throw std::logic_error("next block with suspended calls requires context");
    if (!started_ || status_ != 0) return std::nullopt;
    const auto& blocks = programs_.at(file_).blocks;
    if (index_ == blocks.size()) {
        status_ = 15;
        return std::nullopt;
    }
    std::optional<ScriptTag> result(std::in_place, blocks.at(index_));
    ++index_;
    return result;
}

std::optional<ScriptTag> ScriptScheduler::next_block(CommandQueue& queue, VariableStore& variables) {
    check_scopes(variables);
    if (!started_ || status_ != 0 || queue.size()) return std::nullopt;
    if (!file_.empty()) {
        const auto& blocks = programs_.at(file_).blocks;
        if (index_ < blocks.size()) {
            std::optional<ScriptTag> result(std::in_place, blocks[index_]);
            ++index_;
            return result;
        }
    }

    // Prepare a resumed block before releasing any scopes/snapshots. A copy
    // failure therefore preserves the entire EOF state and its caller chain.
    std::optional<ScriptTag> result;
    std::size_t restores = 0;
    for (auto frame = calls_.rbegin(); frame != calls_.rend(); ++frame) {
        ++restores;
        if (frame->status != 0 || frame->queue.size()) break;
        if (frame->file.empty()) continue;
        const auto& caller = programs_.at(frame->file).blocks;
        if (frame->index < caller.size()) {
            result.emplace(caller[frame->index]);
            break;
        }
    }
    for (std::size_t i = 0; i < restores; ++i) return_from_call(queue, variables);
    if (result) ++index_;
    else if (status_ == 0 && !queue.size()) {
        status_ = 15;
        deadline_.reset();
        deadline_kind_ = ScriptDeadlineKind::time;
        sound_wait_.reset();
        video_wait_.reset();
        text_wait_ = ScriptTextWait::none;
    }
    return result;
}

std::int32_t ScriptScheduler::wait_input(const ScriptTag& tag) {
    const auto input = tag.parameters.find("input");
    return input == tag.parameters.end() ? 0 : wait_decimal(input->second);
}
std::int32_t ScriptScheduler::wait_scenario(const ScriptTag& tag) {
    const auto scenario = tag.parameters.find("scenario");
    return scenario == tag.parameters.end() ? 0 : wait_decimal(scenario->second);
}
void ScriptScheduler::wait(const ScriptTag& tag, std::uint32_t now) {
    if (!started_ || status_ != 0)
        throw std::logic_error("wait requires a started running program");
    check_clock(now);
    if (tag.name != "wait") throw std::invalid_argument("wait handler requires wait tag");
    for (const auto& field : tag.parameters)
        if (field.first != "time" && field.first != "input" && !event_routing_field(tag, field.first))
            { if (!command_log_and_return) throw std::invalid_argument("wait supports only optional time and input"); }
    const auto time = tag.parameters.find("time");
    const auto duration = time == tag.parameters.end() ? std::int32_t{0} : wait_decimal(time->second);
    const bool decision = wait_input(tag) == 1;
    const auto deadline = now + static_cast<std::uint32_t>(duration);
    now_ = now;
    deadline_ = deadline;
    deadline_kind_ = ScriptDeadlineKind::time;
    sound_wait_.reset();
    video_wait_.reset();
    status_ = decision ? 1 : 4;
}
void ScriptScheduler::wait_sound(std::string name, std::uint64_t handle, std::uint32_t now) {
    require_running();
    check_clock(now);
    validate_id(name);
    if (!handle) throw std::invalid_argument("sound wait requires a nonzero captured handle");
    sound_wait_ = ScriptSoundWait{std::move(name), handle};
    deadline_.reset();
    deadline_kind_ = ScriptDeadlineKind::time;
    now_ = now;
    status_ = 4;
}
void ScriptScheduler::wait_sound(std::string name, std::uint64_t handle, std::int32_t input, std::uint32_t now) {
    require_no_dialog();
    if (scene_transition_previous_)
        throw std::logic_error("sound wait during a Scene transition is unsupported");
    if (!started_ || (status_ != 0 && status_ != 1 && status_ != 3 && status_ != 4))
        throw std::logic_error("sound wait requires a started supported caret");
    check_clock(now);
    validate_id(name);
    if (!handle) throw std::invalid_argument("sound wait requires a nonzero captured handle");
    ScriptSoundWait captured{std::move(name), handle};
    sound_wait_ = std::move(captured);
    now_ = now;
    status_ = input == 1 ? 1 : 4;
}
void ScriptScheduler::poll_sound(std::int32_t playing) noexcept {
    if (scene_transition_previous_) return;
    if (status_ == 4 && sound_wait_ && playing == 0) {
        status_ = 0;
        deadline_.reset();
        deadline_kind_ = ScriptDeadlineKind::time;
        sound_wait_.reset();
        text_wait_ = ScriptTextWait::none;
    }
}
void ScriptScheduler::wait_text(ScriptTextWait reason, std::int32_t input, std::uint32_t now) {
    require_no_dialog();
    if (scene_transition_previous_)
        throw std::logic_error("text wait during a Scene transition is unsupported");
    if (!started_ || (status_ != 0 && status_ != 1 && status_ != 3 && status_ != 4))
        throw std::logic_error("text wait requires a started supported caret");
    if (reason != ScriptTextWait::display && reason != ScriptTextWait::clear)
        throw std::invalid_argument("text wait requires an actual text producer");
    check_clock(now);
    text_wait_ = reason;
    now_ = now;
    status_ = input == 1 ? 1 : 4;
}
void ScriptScheduler::wait_timer(std::uint32_t deadline, std::int32_t input, std::uint32_t now) {
    require_no_dialog();
    if (scene_transition_previous_)
        throw std::logic_error("timer wait during a Scene transition is unsupported");
    if (!started_ || (status_ != 0 && status_ != 1 && status_ != 3 && status_ != 4))
        throw std::logic_error("timer wait requires a started supported caret");
    check_clock(now);
    deadline_ = deadline;
    deadline_kind_ = ScriptDeadlineKind::time;
    now_ = now;
    status_ = input == 1 ? 1 : 4;
}
bool ScriptScheduler::has_wait_reasons() const noexcept {
    return time_wait() || sound_wait_ || video_wait_ || text_wait_ != ScriptTextWait::none;
}
void ScriptScheduler::require_serializable_deadlines() const {
    if ((deadline_ && deadline_kind_ == ScriptDeadlineKind::automode)
        || std::any_of(calls_.begin(), calls_.end(), [](const Frame& frame) {
            return frame.deadline && frame.deadline_kind == ScriptDeadlineKind::automode;
        }))
        throw std::logic_error("automode deadline continuation serialization is unsupported");
}
void ScriptScheduler::arm_automode_wait(std::uint32_t now, std::int32_t duration) {
    require_no_dialog();
    if (!started_ || status_ != 1 || scene_transition_previous_)
        throw std::logic_error("automode deadline requires an owned click wait");
    check_clock(now);
    if (has_wait_reasons() || deadline_.value_or(0) != 0) return;
    deadline_ = now + static_cast<std::uint32_t>(duration);
    deadline_kind_ = ScriptDeadlineKind::automode;
    now_ = now;
}
void ScriptScheduler::clear_unflagged_deadline() noexcept {
    if (!has_wait_reasons()) {
        deadline_.reset();
        deadline_kind_ = ScriptDeadlineKind::time;
    }
}
void ScriptScheduler::clear_wait_reasons() noexcept {
    deadline_.reset(); deadline_kind_ = ScriptDeadlineKind::time;
    sound_wait_.reset(); video_wait_.reset(); text_wait_ = ScriptTextWait::none;
}
void ScriptScheduler::release_reason_wait() noexcept {
    if (scene_transition_previous_) return;
    if (status_ == 1 || status_ == 3 || status_ == 4) {
        status_ = 0;
        clear_wait_reasons();
    }
}
void ScriptScheduler::stop() {
    if (scene_transition_previous_)
        throw std::logic_error("Stop during a Scene transition is unsupported");
    if (!started_ || (status_ != 0 && status_ != 1 && status_ != 3 && status_ != 4))
        throw std::logic_error("Stop publication requires a running, waiting or owned Stop program");
    status_ = 3;
}
void ScriptScheduler::release_stop() noexcept {
    if (status_ == 3) {
        status_ = 0;
        clear_wait_reasons();
    }
}
void ScriptScheduler::release_debug_wait() noexcept {
    if (scene_transition_previous_) return;
    if (status_ == 4) status_ = 0;
}
}
