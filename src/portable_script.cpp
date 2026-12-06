// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/portable_script.hpp"
#include "sha1.hpp"
#include <algorithm>
#include <limits>
#include <set>
#include <stdexcept>
#include <type_traits>

namespace selenis {
std::int32_t portable_script_resident_status(std::int32_t status,
    std::optional<std::uint32_t> reference, std::uint32_t version,
    std::optional<std::uint32_t> clock, const PortableScriptResidentValues* residents) {
    const bool view = status == 5 || status == 6;
    if (!view) {
        if (reference) throw std::invalid_argument("ordinary script frame cannot own a resident view");
        return status;
    }
    if (version != 3 || !reference || !residents || !residents->value()
        || *reference != residents->value()->id || *reference != 1)
        throw std::invalid_argument("script view requires its complete paired resident graph");
    const auto& value = *residents->value();
    if (value.kind > ScriptResidentKind::backlog
        || status != (value.kind == ScriptResidentKind::hide ? 5 : 6)
        || (value.previous_status != 0 && value.previous_status != 1
            && value.previous_status != 3 && value.previous_status != 4)
        || (value.entry_clock && (!clock || *value.entry_clock > *clock)))
        throw std::invalid_argument("script resident kind/previous/entry clock differs from actual frame");
    return value.previous_status;
}
namespace {
void program_name(std::string_view name) {
    if (name.empty() || name.size() > ScriptScheduler::maximum_id_bytes)
        throw std::invalid_argument("portable script program/name has invalid length");
    for (const unsigned char c : name)
        if (c < 32 || c > 126) throw std::invalid_argument("portable script name must be printable ASCII");
}
void policy(IdentifierPolicy value) {
    if (value != IdentifierPolicy::strict_utf8 && value != IdentifierPolicy::bounded_bytes)
        throw std::invalid_argument("unsupported portable script identifier policy");
}
struct Charge {
    explicit Charge(PortableScriptLimits limits) : limit(limits.payload_bytes) {
        if (!limit || limit > PortableScriptLimits::maximum_payload_bytes)
            throw std::invalid_argument("invalid portable script payload budget");
    }
    void add(std::size_t bytes) {
        if (bytes > limit - total) throw std::length_error("portable script payload budget exceeded");
        total += bytes;
    }
    std::size_t limit, total = 0, commands = 0, suspended_commands = 0, suspended_bytes = 0, residents = 0;
};
void wait_state(const PortableScriptFrame& frame, const std::optional<std::uint32_t>& clock,
    std::uint32_t version, const PortableScriptResidentValues* residents) {
    const auto status = portable_script_resident_status(frame.status, frame.resident, version, clock, residents);
    if (frame.text_wait != ScriptTextWait::none && frame.text_wait != ScriptTextWait::display
        && frame.text_wait != ScriptTextWait::clear)
        throw std::invalid_argument("unsupported portable script text reason");
    const bool reason = frame.deadline || frame.sound_wait || frame.text_wait != ScriptTextWait::none;
    if (reason && !clock) throw std::invalid_argument("portable script reason requires a captured clock");
    // A native click wait (status1) needs no independent reason: an ordinary
    // story frame suspended at its click wait is the usual in-menu save point.
    // Status4 still requires the timer, text or sound producer it waits for.
    if (status != 0 && status != 1 && status != 3 && status != 15 && !(status == 4 && reason))
        throw std::invalid_argument("unsupported portable script status/producer");
    if (frame.sound_wait) {
        program_name(frame.sound_wait->name);
        if (!frame.sound_wait->instance) throw std::invalid_argument("portable script sound instance must be nonzero");
    }
}
void queue_charge(Charge& charge, std::size_t count, std::size_t bytes, bool suspended) {
    if (count > CommandQueue::maximum_pending || bytes > CommandQueue::maximum_bytes
        || count > ScriptScheduler::maximum_stack_commands - charge.commands)
        throw std::length_error("portable script FIFO count/byte budget exceeded");
    charge.commands += count;
    if (suspended) {
        if (count > ScriptScheduler::maximum_saved_commands - charge.suspended_commands
            || bytes > ScriptScheduler::maximum_saved_bytes - charge.suspended_bytes)
            throw std::length_error("portable script suspended FIFO budget exceeded");
        charge.suspended_commands += count; charge.suspended_bytes += bytes;
    }
    charge.add(bytes);
}
void hash_u64(SHA1& hash, std::uint64_t value) {
    std::string bytes(8, '\0');
    for (unsigned i = 0; i < 8; ++i) bytes[i] = static_cast<char>(value >> (8 * i));
    hash.update(bytes);
}
void hash_string(SHA1& hash, std::string_view value) {
    hash_u64(hash, value.size()); hash.update(std::string(value));
}
template<class Program>
std::string program_hash(const Program& program, IdentifierPolicy profile) {
    bool has_raw_strings = false;
    for (const auto& tag : program.blocks) {
        engine_charset(static_cast<std::int32_t>(tag.string_charset));
        has_raw_strings |= tag.string_charset == EngineCharset::cp932;
    }
    SHA1 hash;
    // Preserve every byte of the existing all-UTF8 identity recipe. A raw
    // program uses a distinct fixed domain and includes each block's selector,
    // so equal payload bytes with another interpretation cannot share identity.
    hash.update(has_raw_strings ? "Selenis logical script identity v2 charset"
                                : "Selenis logical script identity v1");
    hash_u64(hash, profile == IdentifierPolicy::strict_utf8 ? 0 : 1);
    hash_u64(hash, program.blocks.size());
    for (const auto& tag : program.blocks) {
        if (has_raw_strings) hash_u64(hash, static_cast<std::int32_t>(tag.string_charset));
        hash_string(hash, tag.name); hash_string(hash, tag.source);
        hash_u64(hash, static_cast<std::uint32_t>(tag.line));
        hash_u64(hash, tag.loader_lua_complete); hash_u64(hash, tag.event_handler_command);
        hash_u64(hash, tag.parameters.size());
        for (const auto& field : tag.parameters) { hash_string(hash, field.first); hash_string(hash, field.second); }
    }
    hash_u64(hash, program.labels.size());
    for (const auto& label : program.labels) { hash_string(hash, label.first); hash_u64(hash, label.second); }
    return hash.final(); // Content identity, not authentication of hostile input.
}
void variables_charge(Charge& charge, const VariableState& variables) {
    if (!variables.characters.empty() || variables.locals.size() > VariableStore::maximum_scopes)
        throw std::invalid_argument("portable script variables require flat typed banks");
    std::size_t entries = 0, bytes = 0;
    const auto bank = [&](const VariableState& state, bool local) {
        if (!state.characters.empty() || (local && !state.locals.empty()))
            throw std::invalid_argument("portable script variables contain unsupported character/nested banks");
        if (state.entries.size() > VariableStore::maximum_entries - entries)
            throw std::length_error("portable script variable entry budget exceeded");
        entries += state.entries.size(); charge.add(4);
        for (const auto& entry : state.entries) {
            validate_variable_name(entry.first);
            const auto value_bytes = std::holds_alternative<std::int32_t>(entry.second)
                ? sizeof(std::int32_t) : std::get<std::string>(entry.second).size();
            const auto size = entry.first.size() + value_bytes;
            if (size > VariableStore::maximum_bytes - bytes)
                throw std::length_error("portable script variable byte budget exceeded");
            bytes += size; charge.add(size); charge.add(9);
        }
    };
    bank(variables, false);
    for (const auto& local : variables.locals) bank(local, true);
}
Charge validate_state(const PortableScriptState& state, PortableScriptLimits limits,
    const PortableScriptResidentValues* residents = nullptr) {
    Charge charge(limits); charge.add(16); policy(state.identifier_policy);
    if (state.version < 1 || state.version > PortableScriptState::current_version)
        throw std::invalid_argument("unsupported portable script state version");
    if (state.programs.size() > ScriptScheduler::maximum_programs)
        throw std::length_error("portable script program count budget exceeded");
    for (std::size_t i = 0; i < state.programs.size(); ++i) {
        const auto& p = state.programs[i]; program_name(p.source_name);
        if (p.id != i + 1 || p.blocks > ScriptScheduler::maximum_blocks || p.labels > ScriptScheduler::maximum_labels)
            throw std::invalid_argument("invalid portable script program identity/count");
        if (p.content_sha1.size() != 40 || p.content_sha1.find_first_not_of("0123456789abcdef") != std::string::npos)
            throw std::invalid_argument("invalid portable script logical content identity");
        for (std::size_t earlier = 0; earlier < i; ++earlier)
            if (state.programs[earlier].source_name == p.source_name)
                throw std::invalid_argument("duplicate portable script source program name");
        charge.add(12 + p.source_name.size() + p.content_sha1.size());
    }
    if (state.callers.size() > ScriptScheduler::maximum_call_depth)
        throw std::length_error("portable script caller count budget exceeded");
    if (state.live.variable_depth != state.variables.locals.size())
        throw std::invalid_argument("portable script live scope depth differs from typed banks");
    std::uint32_t depth = 0;
    const auto frame = [&](const PortableScriptFrame& f, bool caller) {
        if (state.version < 3 && f.resident)
            throw std::invalid_argument("old Script writer cannot encode resident views");
        wait_state(f, state.clock, state.version, residents);
        charge.add(28 + (state.version >= 2 ? 2 : 0) + (state.version >= 3 ? 4 : 0));
        if (f.resident) ++charge.residents;
        if (f.origin > ScriptFrameOrigin::event_handler || (state.version == 1 && f.origin != ScriptFrameOrigin::program))
            throw std::invalid_argument("unsupported portable script frame origin/version");
        if (f.origin == ScriptFrameOrigin::event_handler) {
            if (!state.started || f.program || f.index || !f.variable_depth
                || (caller ? &f == &state.callers.front() : state.callers.empty()))
                throw std::invalid_argument("portable handler scope lacks its owned caller/program boundary");
        } else if (f.program) {
            if (f.program > state.programs.size() || f.index > state.programs[f.program - 1].blocks)
                throw std::invalid_argument("portable script frame has an invalid program/index reference");
        } else if (state.started || caller || f.index || f.status || f.deadline || f.sound_wait
                   || f.text_wait != ScriptTextWait::none)
            throw std::invalid_argument("portable script transient/empty program frame is unsupported");
        if (f.sound_wait) charge.add(f.sound_wait->name.size() + 8);
        std::size_t bytes = 0;
        for (const auto& tag : f.commands) {
            // The new writer explicitly preserves both existing metadata roles.
            if (state.version == 1 && tag.string_charset != EngineCharset::utf8)
                throw std::invalid_argument("portable script v1 FIFO does not encode raw command charset");
            if (state.version == 1 && tag.event_handler_command)
                throw std::invalid_argument("portable script v1 FIFO does not encode owned handler commands");
            if (state.version >= 2) charge.add(4);
            const auto size = validate_tag(tag);
            if (size > CommandQueue::maximum_bytes - bytes)
                throw std::length_error("portable script FIFO byte budget exceeded");
            bytes += size;
        }
        queue_charge(charge, f.commands.size(), bytes, caller);
        if (caller) {
            if (!f.variable_depth || f.variable_depth > VariableStore::maximum_scopes
                || (depth && f.variable_depth != depth + 1))
                throw std::invalid_argument("portable script caller scope nesting is invalid");
            depth = f.variable_depth;
        }
    };
    for (const auto& caller : state.callers) frame(caller, true);
    frame(state.live, false);
    if ((!state.callers.empty() && depth != state.live.variable_depth)
        || (!state.started && (state.live.program || state.clock || !state.callers.empty())))
        throw std::invalid_argument("portable script initial/caller context is inconsistent");
    if (charge.residents != (residents && residents->value() ? 1u : 0u))
        throw std::invalid_argument("script resident graph is orphaned or shared by multiple frames");
    variables_charge(charge, state.variables);
    return charge;
}
}

class PortableScriptAccess {
    static void supported(const ScriptScheduler& s, const PortableScriptResidentCapture* residents = nullptr) {
        s.require_no_dialog();
        std::size_t count = 0;
        const auto frame = [&](std::int32_t status, const auto& weak) {
            const std::weak_ptr<const ScriptResidentActivity> empty;
            const bool carries = weak.owner_before(empty) || empty.owner_before(weak);
            if (status == 5 || status == 6) {
                const auto held = weak.lock();
                if (!residents || !held || held != residents->activity_ || !residents->values_.value()
                    || status != (held->kind() == ScriptResidentKind::hide ? 5 : 6))
                    throw std::logic_error("portable script view lost its qualified actual resident lease");
                ++count;
            } else if (carries || (status != 0 && status != 1 && status != 3 && status != 4 && status != 15))
                throw std::logic_error("portable script ordinary frame carries an invalid resident producer");
        };
        frame(s.status_, s.resident_);
        for (const auto& saved : s.calls_) frame(saved.status, saved.resident);
        if (count != (residents && residents->activity_ ? 1u : 0u))
            throw std::logic_error("portable script resident view has no unique actual Frame");
        if (s.scene_transition_previous_ || s.video_wait_)
            throw std::logic_error("portable script active transition/video is unsupported");
        const auto frame_origin = [](std::string_view file, std::size_t index, ScriptFrameOrigin origin, bool empty_allowed) {
            if (origin > ScriptFrameOrigin::event_handler
                || (origin == ScriptFrameOrigin::event_handler ? (!file.empty() || index || !empty_allowed) : (file.empty() && empty_allowed)))
                throw std::logic_error("portable script frame has no supported actual execution producer");
        };
        frame_origin(s.file_,s.index_,s.origin_,!s.calls_.empty());
        if (s.started_ && s.file_.empty() && s.origin_ != ScriptFrameOrigin::event_handler)
            throw std::logic_error("portable script empty started frame has no owned handler producer");
        for (std::size_t i = 0; i < s.calls_.size(); ++i) {
            const auto& frame = s.calls_[i];
            if (frame.video_wait) throw std::logic_error("portable script caller video frame is unsupported");
            frame_origin(frame.file,frame.index,frame.origin,i != 0);
            if (frame.file.empty() && frame.origin != ScriptFrameOrigin::event_handler)
                throw std::logic_error("portable script empty caller has no owned handler producer");
        }
    }
public:
    static PortableScriptState capture(const ScriptScheduler& s, const CommandQueue& active,
                                      const VariableStore& variables, PortableScriptLimits limits,
                                      PortableScriptCaptureBindings* captured,
                                      const PortableScriptResidentCapture* residents = nullptr) {
        supported(s, residents);
        s.require_serializable_deadlines();
        // Admit all logical queue/bank bytes before making their owning copies.
        Charge preflight(limits); preflight.add(16 + variables.byte_count());
        preflight.add(4 * (variables.scope_depth() + 1) + 9 * variables.size());
        for (const auto& p : s.programs_) preflight.add(52 + p.first.size());
        const auto count_frame = [&](const CommandQueue& queue, const auto& sound, bool caller) {
            preflight.add(34 + (sound ? sound->name.size() + 8 : 0));
            queue_charge(preflight, queue.size(), queue.byte_count(), caller);
            preflight.add(4 * queue.size());
        };
        for (const auto& f : s.calls_) count_frame(f.queue, f.sound_wait, true);
        count_frame(active, s.sound_wait_, false);
        PortableScriptState result;
        PortableScriptCaptureBindings next_capture;
        result.identifier_policy = s.identifier_policy_; result.started = s.started_; result.clock = s.now_;
        std::map<std::string, std::uint32_t, std::less<>> ids;
        for (const auto& p : s.programs_) {
            const auto id = static_cast<std::uint32_t>(result.programs.size() + 1);
            ids.emplace(p.first, id);
            result.programs.push_back({id, p.first, static_cast<std::uint32_t>(p.second.blocks.size()),
                static_cast<std::uint32_t>(p.second.labels.size()), program_hash(p.second, s.identifier_policy_)});
        }
        const auto frame = [&](const auto& f, const CommandQueue& queue, std::size_t scope) {
            if (f.index > UINT32_MAX || scope > UINT32_MAX)
                throw std::out_of_range("portable script frame numeric range exceeded");
            PortableScriptFrame copy;
            copy.program = f.file.empty() ? 0 : ids.at(f.file); copy.index = static_cast<std::uint32_t>(f.index);
            copy.variable_depth = static_cast<std::uint32_t>(scope); copy.status = f.status; copy.origin = f.origin;
            copy.deadline = f.deadline; copy.text_wait = f.text_wait;
            if (f.resident.lock()) copy.resident = residents->values_.value()->id;
            if (f.sound_wait) {
                const auto binding = next_capture.sounds.emplace(f.sound_wait->handle, next_capture.sounds.size() + 1);
                copy.sound_wait = PortableScriptSoundWait{f.sound_wait->name, binding.first->second};
            }
            copy.commands = queue.snapshot(); return copy;
        };
        for (const auto& f : s.calls_) result.callers.push_back(frame(f, f.queue, f.variable_depth));
        // The private live fields have the same value shape as a suspended frame.
        ScriptScheduler::Frame live{s.file_, s.index_, s.status_, s.deadline_, s.sound_wait_, {},
            variables.scope_depth(), s.text_wait_, {}, s.origin_, s.resident_};
        result.live = frame(live, active, variables.scope_depth()); result.variables = variables.snapshot();
        validate_state(result, limits, residents ? &residents->values_ : nullptr);
        if (captured) captured->sounds.swap(next_capture.sounds);
        return result;
    }
    static void restore(ScriptScheduler& target, CommandQueue& active, VariableStore& variables,
                        const PortableScriptState& state, const PortableScriptBindings& bindings,
                        PortableScriptLimits limits, const PortableScriptResidentValues* residents = nullptr,
                        const PortableScriptResidentBindings* resident_bindings = nullptr) {
        supported(target); const auto charge = validate_state(state, limits, residents);
        if (residents && residents->value()) {
            const auto& value = *residents->value();
            const auto activity = resident_bindings ? resident_bindings->activity_ : nullptr;
            if (!activity || resident_bindings->id_ != value.id || activity->kind() != value.kind
                || activity->previous_status() != value.previous_status
                || activity->entry_clock() != value.entry_clock
                || activity->previous_touch_hold() != value.previous_touch_hold)
                throw std::invalid_argument("portable script isolated resident owner does not match value graph");
        } else if (resident_bindings && (resident_bindings->activity_ || resident_bindings->id_))
            throw std::invalid_argument("portable script has extra prepared resident owner");
        if (state.identifier_policy != target.identifier_policy_)
            throw std::invalid_argument("portable script parser identity differs from destination");
        if (bindings.programs.size() != state.programs.size())
            throw std::invalid_argument("portable script program bindings are incomplete/extra");
        std::set<std::string> mapped;
        for (const auto& p : state.programs) {
            const auto binding = bindings.programs.find(p.id);
            if (binding == bindings.programs.end()) throw std::invalid_argument("missing portable script program binding");
            program_name(binding->second);
            const auto dest = target.programs_.find(binding->second);
            if (dest == target.programs_.end() || !mapped.insert(binding->second).second
                || dest->second.blocks.size() != p.blocks || dest->second.labels.size() != p.labels
                || program_hash(dest->second, target.identifier_policy_) != p.content_sha1)
                throw std::invalid_argument("portable script destination logical program differs");
        }
        std::set<std::uint64_t> instances, handles;
        const auto sound = [&](const PortableScriptFrame& frame) {
            if (!frame.sound_wait) return;
            const auto& wait = *frame.sound_wait;
            const auto binding = bindings.sounds.find(wait.instance);
            if (binding == bindings.sounds.end() || binding->second.name != wait.name || !binding->second.handle)
                throw std::invalid_argument("portable script sound instance binding differs/missing");
            if (instances.insert(wait.instance).second && !handles.insert(binding->second.handle).second)
                throw std::invalid_argument("distinct portable script sound instances cannot merge");
        };
        for (const auto& f : state.callers) sound(f);
        sound(state.live);
        if (instances.size() != bindings.sounds.size())
            throw std::invalid_argument("portable script sound bindings contain extra instances");

        // Exact typed replacement deliberately bypasses native text/merge policy.
        VariableStore next_variables;
        const auto put = [&](const auto& entry, VariableTarget target) {
            if (const auto* number = std::get_if<std::int32_t>(&entry.second))
                next_variables.set(entry.first, *number, target);
            else next_variables.set_bytes(entry.first, std::get<std::string>(entry.second), target);
        };
        for (const auto& entry : state.variables.entries) put(entry, VariableTarget::main);
        for (const auto& local : state.variables.locals) {
            next_variables.push_scope();
            for (const auto& entry : local.entries) put(entry, VariableTarget::current);
        }
        ScriptScheduler next(target); CommandQueue next_active;
        const auto queue = [](const std::vector<ScriptTag>& tags) {
            CommandQueue result; for (const auto& tag : tags) result.push(tag); return result;
        };
        const auto frame = [&](const PortableScriptFrame& f) {
            std::optional<ScriptSoundWait> restored_sound;
            if (f.sound_wait) restored_sound = ScriptSoundWait{f.sound_wait->name, bindings.sounds.at(f.sound_wait->instance).handle};
            return ScriptScheduler::Frame{f.program ? bindings.programs.at(f.program) : std::string{},
                f.index, f.status, f.deadline, std::move(restored_sound), queue(f.commands),
                f.variable_depth, f.text_wait, {}, f.origin,
                f.resident ? std::weak_ptr<const ScriptResidentActivity>(resident_bindings->activity_)
                           : std::weak_ptr<const ScriptResidentActivity>{}};
        };
        next.calls_.clear(); next.calls_.reserve(state.callers.size());
        for (const auto& f : state.callers) next.calls_.push_back(frame(f));
        auto live = frame(state.live); next_active = std::move(live.queue);
        next.file_ = std::move(live.file); next.index_ = live.index; next.status_ = live.status;
        next.deadline_ = live.deadline; next.sound_wait_ = std::move(live.sound_wait);
        next.deadline_kind_ = ScriptDeadlineKind::time;
        next.text_wait_ = live.text_wait; next.video_wait_.reset(); next.now_ = state.clock;
        next.started_ = state.started; next.origin_ = live.origin;
        next.resident_ = std::move(live.resident); next.saved_commands_ = charge.suspended_commands;
        next.saved_bytes_ = charge.suspended_bytes;
        static_assert(std::is_nothrow_move_assignable_v<ScriptScheduler>);
        static_assert(std::is_nothrow_move_assignable_v<CommandQueue>);
        static_assert(std::is_nothrow_move_assignable_v<VariableStore>);
        target = std::move(next); active = std::move(next_active); variables = std::move(next_variables);
    }
};
std::string portable_script_program_sha1(const std::vector<ScriptTag>& blocks,
    const std::map<std::string, std::size_t>& labels, IdentifierPolicy profile) {
    policy(profile);
    struct View {
        const std::vector<ScriptTag>& blocks;
        const std::map<std::string, std::size_t>& labels;
    };
    return program_hash(View{blocks, labels}, profile);
}
PortableScriptState export_portable_script_state(const ScriptScheduler& scheduler,
    const CommandQueue& commands, const VariableStore& variables, PortableScriptLimits limits,
    PortableScriptCaptureBindings* captured) {
    return PortableScriptAccess::capture(scheduler, commands, variables, limits, captured);
}
std::size_t portable_script_payload_bytes(const PortableScriptState& state, PortableScriptLimits limits) {
    return validate_state(state, limits).total;
}
void restore_portable_script_state(ScriptScheduler& scheduler, CommandQueue& commands,
    VariableStore& variables, const PortableScriptState& state,
    const PortableScriptBindings& bindings, PortableScriptLimits limits) {
    PortableScriptAccess::restore(scheduler, commands, variables, state, bindings, limits);
}
PortableScriptState export_portable_script_state(const ScriptScheduler& s, const CommandQueue& q,
    const VariableStore& v, const PortableScriptResidentCapture& residents, PortableScriptLimits limits,
    PortableScriptCaptureBindings* captured) {
    return PortableScriptAccess::capture(s,q,v,limits,captured,&residents);
}
std::size_t portable_script_payload_bytes(const PortableScriptState& state,
    const PortableScriptResidentValues& residents, PortableScriptLimits limits) {
    return validate_state(state,limits,&residents).total;
}
void restore_portable_script_state(ScriptScheduler& s, CommandQueue& q, VariableStore& v,
    const PortableScriptState& state, const PortableScriptBindings& bindings,
    const PortableScriptResidentValues& residents, const PortableScriptResidentBindings& prepared,
    PortableScriptLimits limits) {
    PortableScriptAccess::restore(s,q,v,state,bindings,limits,&residents,&prepared);
}
}
