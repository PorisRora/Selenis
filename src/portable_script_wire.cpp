// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/portable_script_wire.hpp"
#include <array>
#include <limits>
#include <stdexcept>

namespace selenis {
namespace {
constexpr std::string_view magic{"SELSCRP\0", 8};
constexpr std::size_t header_bytes = 48;
constexpr std::uint32_t wire_version = 3;
static_assert(ScriptScheduler::maximum_programs <= UINT32_MAX); // Descriptor IDs/counts already use u32.
static_assert(ScriptScheduler::maximum_stack_frames == 33);
static_assert(VariableStore::maximum_scopes == 32);

void invalid(const char* message) { throw std::invalid_argument(message); }
void bounded(std::size_t value, std::size_t maximum, const char* message) {
    if (value > maximum) throw std::length_error(message);
}
void check_limits(PortableScriptWireLimits limits) {
    if (!limits.wire_bytes || limits.wire_bytes > PortableScriptWireLimits::maximum_wire_bytes
        || !limits.state.payload_bytes || limits.state.payload_bytes > PortableScriptLimits::maximum_payload_bytes)
        invalid("invalid portable script wire/state budget");
}
struct Charge {
    std::size_t limit, total = 0, commands = 0, suspended = 0, suspended_bytes = 0;
    std::size_t entries = 0, variable_bytes = 0, residents = 0;
    void add(std::size_t size) {
        if (size > limit - total) throw std::length_error("portable script logical payload budget exceeded");
        total += size;
    }
};
struct Reader {
    std::string_view bytes;
    std::size_t cursor = 0;
    std::string_view take(std::size_t size) {
        if (size > bytes.size() - cursor) invalid("truncated portable script wire");
        const auto result = bytes.substr(cursor, size); cursor += size; return result;
    }
    std::uint64_t number(unsigned size) {
        const auto value = take(size); std::uint64_t result = 0;
        for (unsigned i = 0; i < size; ++i)
            result |= std::uint64_t(static_cast<unsigned char>(value[i])) << (i * 8);
        return result;
    }
    std::uint8_t u8() { return static_cast<std::uint8_t>(number(1)); }
    std::uint16_t u16() { return static_cast<std::uint16_t>(number(2)); }
    std::uint32_t u32() { return static_cast<std::uint32_t>(number(4)); }
    std::uint64_t u64() { return number(8); }
    std::int32_t i32() {
        const auto value = u32();
        if (value <= static_cast<std::uint32_t>(INT32_MAX)) return static_cast<std::int32_t>(value);
        return -1 - static_cast<std::int32_t>(UINT32_MAX - value);
    }
    std::string_view string(std::size_t maximum) {
        const auto size = u32(); bounded(size, maximum, "portable script string bound exceeded");
        return take(size);
    }
};
struct Writer {
    std::size_t limit, size = 0;
    std::string* output;
    void raw(std::string_view value) {
        if (value.size() > limit - size) throw std::length_error("portable script wire budget exceeded");
        size += value.size(); if (output) output->append(value);
    }
    void number(std::uint64_t value, unsigned count) {
        char bytes[8];
        for (unsigned i = 0; i < count; ++i) bytes[i] = static_cast<char>(value >> (i * 8));
        raw({bytes, count});
    }
    void u8(std::uint8_t value) { number(value, 1); }
    void u16(std::uint16_t value) { number(value, 2); }
    void u32(std::uint32_t value) { number(value, 4); }
    void u64(std::uint64_t value) { number(value, 8); }
    void i32(std::int32_t value) { u32(static_cast<std::uint32_t>(value)); }
    void string(std::string_view value) {
        bounded(value.size(), UINT32_MAX, "portable script string length is not representable");
        u32(static_cast<std::uint32_t>(value.size())); raw(value);
    }
};
bool identifier(std::string_view value) {
    if (value.empty() || value.size() > 128) return false;
    for (const unsigned char c : value) if (c < 32 || c == 127) return false;
    return true;
}
void name(std::string_view value) {
    if (value.empty() || value.size() > ScriptScheduler::maximum_id_bytes)
        invalid("invalid portable script program/sound name length");
    for (const unsigned char c : value)
        if (c < 32 || c > 126) invalid("portable script program/sound name is not printable ASCII");
}
struct ProgramView { std::string_view name; std::uint32_t blocks = 0; };
struct FrameView {
    std::uint32_t depth = 0;
    std::uint64_t sound = 0;
    std::string_view sound_name;
};
std::size_t read_tag(Reader& reader, ScriptTag* owned, std::uint32_t version) {
    const auto tag_name = reader.string(128);
    const auto source = reader.string(1024);
    const auto line = reader.i32(); const auto flags = reader.u8();
    if (flags & ~std::uint8_t{3}) invalid("unknown portable script tag flags");
    if (version == 1 && (flags & 2)) invalid("portable script v1 FIFO handler producer is unsupported");
    const auto charset = version >= 2 ? engine_charset(reader.i32()) : EngineCharset::utf8;
    if ((flags & 2) && (!source.empty() || line != 0 || (flags & 1)))
        invalid("portable script handler metadata requires empty source and line zero");
    if ((!identifier(tag_name) && !conditional_command(tag_name) && !((flags & 2) && tag_name.empty())) || line < -1
        || source.find('\0') != source.npos) invalid("invalid portable script tag name/source/line");
    const auto count = reader.u32(); bounded(count, 128, "portable script parameter count exceeded");
    std::size_t size = tag_name.size() + source.size();
    std::string_view previous; bool has_previous = false, empty_script = false;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto key = reader.string(128), value = reader.string(16 * 1024);
        if ((!identifier(key) && !conditional_index_field(tag_name, key))
            || (has_previous && !(previous < key))) invalid("invalid/duplicate/noncanonical portable script parameter key");
        dollar_passes(value); size += key.size() + value.size();
        if (key == "script" && value.empty()) empty_script = true;
        if (owned) owned->parameters.emplace(std::string(key), std::string(value));
        previous = key; has_previous = true;
    }
    bounded(size, 64 * 1024, "portable script tag bytes exceeded");
    if ((flags & 1) && (tag_name != "lua" || !empty_script)) invalid("invalid portable script loader metadata");
    if (owned) {
        owned->name.assign(tag_name); owned->source.assign(source); owned->line = line;
        owned->loader_lua_complete = (flags & 1) != 0; owned->event_handler_command = (flags & 2) != 0;
        owned->string_charset = charset;
    }
    return size;
}
FrameView read_frame(Reader& reader, PortableScriptFrame* owned, Charge& charge,
    const std::array<ProgramView, ScriptScheduler::maximum_programs>& programs,
    std::uint32_t program_count, bool started, bool clock, bool caller,
    std::uint32_t version, bool handler_parent, std::optional<std::uint32_t> root_clock,
    const PortableScriptResidentValues* residents) {
    const auto program = reader.u32(), index = reader.u32(), depth = reader.u32();
    const auto status = reader.i32(); const auto flags = reader.u8(), text = reader.u8();
    if ((flags & ~std::uint8_t{3}) || reader.u16() != 0 || text > 2)
        invalid("unsupported portable script frame flags/text/reserved");
    const auto origin = version >= 2 ? static_cast<ScriptFrameOrigin>(reader.u8()) : ScriptFrameOrigin::program;
    if ((version >= 2 && reader.u8()) || origin > ScriptFrameOrigin::event_handler)
        invalid("unsupported portable script frame origin/reserved");
    const auto resident = version >= 3 ? reader.u32() : 0;
    const auto effective_status = portable_script_resident_status(status,
        resident ? std::optional<std::uint32_t>(resident) : std::nullopt, version, root_clock, residents);
    if (resident) ++charge.residents;
    const auto deadline = reader.u32();
    if (!(flags & 1) && deadline != 0) invalid("absent portable script deadline must be zero");
    const bool reason = flags || text;
    // Same status/producer rule as the DTO validator: a plain click wait (1)
    // needs no reason, while status4 requires its timer/text/sound producer.
    if ((reason && !clock) || (effective_status != 0 && effective_status != 1 && effective_status != 3
        && effective_status != 15 && !(effective_status == 4 && reason)))
        invalid("unsupported portable script status/reason/clock");
    if (origin == ScriptFrameOrigin::event_handler) {
        if (!started || program || index || !depth || !handler_parent)
            invalid("portable script handler scope lacks its owned caller/program boundary");
    } else if (program) {
        if (!started || program > program_count || index > programs[program - 1].blocks)
            invalid("invalid portable script program/index reference");
    } else if (started || caller || index || status || reason)
        invalid("unsupported portable script empty/transient frame");
    FrameView result{depth, 0, {}}; charge.add(28 + (version >= 2 ? 2 : 0) + (version >= 3 ? 4 : 0));
    if (flags & 2) {
        result.sound_name = reader.string(ScriptScheduler::maximum_id_bytes); name(result.sound_name);
        result.sound = reader.u64(); if (!result.sound) invalid("portable script sound instance is zero");
        charge.add(result.sound_name.size() + 8);
    }
    const auto count = reader.u32(); bounded(count, CommandQueue::maximum_pending, "portable script FIFO count exceeded");
    bounded(count, ScriptScheduler::maximum_stack_commands - charge.commands, "portable script aggregate FIFO count exceeded");
    charge.commands += count;
    if (caller) {
        bounded(count, ScriptScheduler::maximum_saved_commands - charge.suspended, "portable script suspended FIFO count exceeded");
        charge.suspended += count;
    }
    if (owned) {
        owned->program = program; owned->index = index; owned->variable_depth = depth; owned->status = status; owned->origin = origin;
        if (resident) owned->resident = resident;
        if (flags & 1) owned->deadline = deadline;
        if (flags & 2) owned->sound_wait = PortableScriptSoundWait{std::string(result.sound_name), result.sound};
        owned->text_wait = text == 0 ? ScriptTextWait::none : text == 1 ? ScriptTextWait::display : ScriptTextWait::clear;
        owned->commands.reserve(count);
    }
    std::size_t bytes = 0;
    for (std::uint32_t i = 0; i < count; ++i) {
        ScriptTag tag; const auto size = read_tag(reader, owned ? &tag : nullptr,version);
        if (version >= 2) charge.add(4);
        bounded(size, CommandQueue::maximum_bytes - bytes, "portable script FIFO bytes exceeded"); bytes += size;
        if (owned) owned->commands.push_back(std::move(tag));
    }
    if (caller) {
        bounded(bytes, ScriptScheduler::maximum_saved_bytes - charge.suspended_bytes,
            "portable script suspended FIFO bytes exceeded");
        charge.suspended_bytes += bytes;
        if (!depth || depth > VariableStore::maximum_scopes) invalid("invalid portable script caller depth");
    }
    charge.add(bytes); return result;
}
void read_bank(Reader& reader, VariableState* owned, Charge& charge) {
    if (reader.u32() != 0) invalid("portable script character bank is unsupported");
    const auto count = reader.u32();
    bounded(count, VariableStore::maximum_entries - charge.entries, "portable script variable count exceeded");
    charge.entries += count; charge.add(4);
    std::string_view previous; bool has_previous = false;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto key = reader.string(128); validate_variable_name(key);
        if (has_previous && !(previous < key)) invalid("duplicate/noncanonical portable script variable key");
        previous = key; has_previous = true;
        const auto kind = reader.u8(); std::int32_t integer = 0; std::string_view bytes;
        if (kind == 0) integer = reader.i32();
        else if (kind == 1) bytes = reader.string(VariableStore::maximum_bytes);
        else invalid("unknown portable script variable type");
        const auto size = key.size() + (kind == 0 ? 4 : bytes.size());
        bounded(size, VariableStore::maximum_bytes - charge.variable_bytes, "portable script variable bytes exceeded");
        charge.variable_bytes += size; charge.add(size); charge.add(9);
        if (owned) {
            if (kind == 0) owned->entries.emplace(std::string(key), integer);
            else owned->entries.emplace(std::string(key), std::string(bytes));
        }
    }
    if (reader.u32() != 0) invalid("portable script nested local bank is unsupported");
}
std::size_t parse(std::string_view input, PortableScriptWireLimits limits, PortableScriptState* owned,
    const PortableScriptResidentValues* residents = nullptr) {
    Reader reader{input};
    if (reader.take(magic.size()) != magic) invalid("unsupported portable script wire magic");
    const auto format = reader.u32(), version = reader.u32();
    if (!((format == 1 && version == 1) || (format == 2 && version == 2)
        || (format == wire_version && version == 3)))
        invalid("unsupported portable script wire/version");
    if (reader.u64() != input.size() - header_bytes) invalid("portable script body length differs");
    const auto policy = reader.u8(), started = reader.u8(), clock_present = reader.u8(), reserved = reader.u8();
    const auto clock = reader.u32(), program_count = reader.u32(), caller_count = reader.u32(), local_count = reader.u32();
    if (policy > 1 || started > 1 || clock_present > 1 || reserved || reader.u32()
        || (!clock_present && clock)) invalid("invalid portable script header flags/clock/reserved");
    bounded(program_count, ScriptScheduler::maximum_programs, "portable script program count exceeded");
    bounded(caller_count, ScriptScheduler::maximum_call_depth, "portable script caller count exceeded");
    bounded(local_count, VariableStore::maximum_scopes, "portable script local bank count exceeded");
    Charge charge{limits.state.payload_bytes}; charge.add(16);
    std::array<ProgramView, ScriptScheduler::maximum_programs> programs{};
    if (owned) {
        owned->version = version;
        owned->identifier_policy = policy == 0 ? IdentifierPolicy::strict_utf8 : IdentifierPolicy::bounded_bytes;
        owned->started = started != 0; if (clock_present) owned->clock = clock;
        owned->programs.reserve(program_count); owned->callers.reserve(caller_count); owned->variables.locals.reserve(local_count);
    }
    for (std::uint32_t i = 0; i < program_count; ++i) {
        const auto id = reader.u32(), blocks = reader.u32(), labels = reader.u32();
        const auto source = reader.string(ScriptScheduler::maximum_id_bytes), sha1 = reader.take(40); name(source);
        if (id != i + 1 || blocks > ScriptScheduler::maximum_blocks || labels > ScriptScheduler::maximum_labels
            || sha1.find_first_not_of("0123456789abcdef") != sha1.npos) invalid("invalid portable script program descriptor");
        for (std::uint32_t earlier = 0; earlier < i; ++earlier)
            if (programs[earlier].name == source) invalid("duplicate portable script program name");
        programs[i] = {source, blocks}; charge.add(12 + source.size() + 40);
        if (owned) owned->programs.push_back({id, std::string(source), blocks, labels, std::string(sha1)});
    }
    std::array<FrameView, ScriptScheduler::maximum_stack_frames> frames{};
    frames[0] = read_frame(reader, owned ? &owned->live : nullptr, charge, programs, program_count,
        started != 0, clock_present != 0, false,version,caller_count != 0,
        clock_present ? std::optional<std::uint32_t>(clock) : std::nullopt, residents);
    if (frames[0].depth != local_count) invalid("portable script live depth differs from local banks");
    std::uint32_t depth = 0;
    for (std::uint32_t i = 0; i < caller_count; ++i) {
        PortableScriptFrame frame;
        frames[i + 1] = read_frame(reader, owned ? &frame : nullptr, charge, programs, program_count,
            started != 0, clock_present != 0, true,version,i != 0,
            clock_present ? std::optional<std::uint32_t>(clock) : std::nullopt, residents);
        if (depth && frames[i + 1].depth != depth + 1) invalid("invalid portable script caller nesting");
        depth = frames[i + 1].depth; if (owned) owned->callers.push_back(std::move(frame));
    }
    if (charge.residents != (residents && residents->value() ? 1u : 0u))
        invalid("portable script wire resident graph is orphaned or shared by multiple frames");
    if ((caller_count && depth != frames[0].depth) || (!started && (clock_present || caller_count)))
        invalid("inconsistent portable script initial/caller context");
    for (std::uint32_t i = 0; i <= caller_count; ++i)
        for (std::uint32_t earlier = 0; earlier < i; ++earlier)
            if (frames[i].sound && frames[i].sound == frames[earlier].sound
                && frames[i].sound_name != frames[earlier].sound_name)
                invalid("portable script shared sound instance has conflicting names");
    read_bank(reader, owned ? &owned->variables : nullptr, charge);
    for (std::uint32_t i = 0; i < local_count; ++i) {
        VariableState local; read_bank(reader, owned ? &local : nullptr, charge);
        if (owned) owned->variables.locals.push_back(std::move(local));
    }
    if (reader.cursor != input.size()) invalid("trailing portable script wire bytes");
    return charge.total;
}
void write_tag(Writer& writer, const ScriptTag& tag, std::uint32_t version) {
    writer.string(tag.name); writer.string(tag.source); writer.i32(tag.line);
    writer.u8((tag.loader_lua_complete ? 1 : 0) | (tag.event_handler_command ? 2 : 0));
    if (version >= 2) writer.i32(static_cast<std::int32_t>(tag.string_charset));
    writer.u32(static_cast<std::uint32_t>(tag.parameters.size()));
    for (const auto& field : tag.parameters) { writer.string(field.first); writer.string(field.second); }
}
void write_frame(Writer& writer, const PortableScriptFrame& frame, std::uint32_t version) {
    writer.u32(frame.program); writer.u32(frame.index); writer.u32(frame.variable_depth); writer.i32(frame.status);
    writer.u8((frame.deadline ? 1 : 0) | (frame.sound_wait ? 2 : 0));
    writer.u8(frame.text_wait == ScriptTextWait::none ? 0 : frame.text_wait == ScriptTextWait::display ? 1 : 2);
    writer.u16(0);
    if (version >= 2) { writer.u8(static_cast<std::uint8_t>(frame.origin)); writer.u8(0); }
    if (version >= 3) writer.u32(frame.resident.value_or(0));
    writer.u32(frame.deadline.value_or(0));
    if (frame.sound_wait) { writer.string(frame.sound_wait->name); writer.u64(frame.sound_wait->instance); }
    writer.u32(static_cast<std::uint32_t>(frame.commands.size()));
    for (const auto& tag : frame.commands) write_tag(writer, tag,version);
}
void write_bank(Writer& writer, const VariableState& bank) {
    writer.u32(0); writer.u32(static_cast<std::uint32_t>(bank.entries.size()));
    for (const auto& entry : bank.entries) {
        writer.string(entry.first);
        if (const auto* integer = std::get_if<std::int32_t>(&entry.second)) { writer.u8(0); writer.i32(*integer); }
        else { writer.u8(1); writer.string(std::get<std::string>(entry.second)); }
    }
    writer.u32(0);
}
void write(Writer& writer, const PortableScriptState& state, std::size_t body_bytes) {
    writer.raw(magic); writer.u32(state.version); writer.u32(state.version); writer.u64(body_bytes);
    writer.u8(state.identifier_policy == IdentifierPolicy::strict_utf8 ? 0 : 1);
    writer.u8(state.started ? 1 : 0); writer.u8(state.clock ? 1 : 0); writer.u8(0); writer.u32(state.clock.value_or(0));
    writer.u32(static_cast<std::uint32_t>(state.programs.size())); writer.u32(static_cast<std::uint32_t>(state.callers.size()));
    writer.u32(static_cast<std::uint32_t>(state.variables.locals.size())); writer.u32(0);
    for (const auto& p : state.programs) {
        writer.u32(p.id); writer.u32(p.blocks); writer.u32(p.labels); writer.string(p.source_name); writer.raw(p.content_sha1);
    }
    write_frame(writer, state.live,state.version);
    for (const auto& caller : state.callers) write_frame(writer, caller,state.version);
    write_bank(writer, state.variables);
    for (const auto& local : state.variables.locals) write_bank(writer, local);
}
}
namespace {
std::string encode_script(const PortableScriptState& state, PortableScriptWireLimits limits,
    const PortableScriptResidentValues* residents) {
    check_limits(limits);
    if (residents) portable_script_payload_bytes(state,*residents,limits.state);
    else portable_script_payload_bytes(state, limits.state);
    std::array<const PortableScriptFrame*, ScriptScheduler::maximum_stack_frames> frames{};
    frames[0] = &state.live;
    for (std::size_t i = 0; i < state.callers.size(); ++i) frames[i + 1] = &state.callers[i];
    for (std::size_t i = 0; i <= state.callers.size(); ++i)
        for (std::size_t earlier = 0; earlier < i; ++earlier)
            if (frames[i]->sound_wait && frames[earlier]->sound_wait
                && frames[i]->sound_wait->instance == frames[earlier]->sound_wait->instance
                && frames[i]->sound_wait->name != frames[earlier]->sound_wait->name)
                invalid("portable script shared sound instance has conflicting names");
    // The fixed-size pass admits framing bytes before reserve/append allocations.
    Writer count{limits.wire_bytes, 0, nullptr}; write(count, state, 0);
    std::string result; result.reserve(count.size);
    Writer writer{limits.wire_bytes, 0, &result}; write(writer, state, count.size - header_bytes);
    // Enforce the borrowed-view rules also on producer output (including shared
    // sound-instance consistency), without introducing a second owning copy.
    parse(result, limits, nullptr,residents); return result;
}
PortableScriptState decode_script(std::string_view bytes, PortableScriptWireLimits limits,
    const PortableScriptResidentValues* residents) {
    check_limits(limits); bounded(bytes.size(), limits.wire_bytes, "portable script wire budget exceeded");
    if (bytes.size() < header_bytes) invalid("truncated portable script header");
    const auto preflight_bytes = parse(bytes, limits, nullptr,residents);
    PortableScriptState result; parse(bytes, limits, &result,residents);
    const auto logical_bytes = residents ? portable_script_payload_bytes(result,*residents,limits.state)
                                        : portable_script_payload_bytes(result, limits.state);
    if (logical_bytes != preflight_bytes)
        throw std::logic_error("portable script preflight differs from DTO validation");
    return result;
}
}
std::string encode_portable_script_state(const PortableScriptState& s, PortableScriptWireLimits l) {
    return encode_script(s,l,nullptr);
}
PortableScriptState decode_portable_script_state(std::string_view b, PortableScriptWireLimits l) {
    return decode_script(b,l,nullptr);
}
std::string encode_portable_script_state(const PortableScriptState& s,
    const PortableScriptResidentValues& residents, PortableScriptWireLimits l) {
    return encode_script(s,l,&residents);
}
PortableScriptState decode_portable_script_state(std::string_view b,
    const PortableScriptResidentValues& residents, PortableScriptWireLimits l) {
    return decode_script(b,l,&residents);
}
}
