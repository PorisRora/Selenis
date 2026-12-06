// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/portable_layer_timeline.hpp"
#include "portable_layer_identity.hpp"
#include "portable_layer_timeline_access.hpp"
#include "portable_value_io.hpp"
#include <cstring>
#include <algorithm>
#include <set>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
bool same(float left, float right) noexcept {
    std::uint32_t a, b;
    std::memcpy(&a, &left, sizeof(a)); std::memcpy(&b, &right, sizeof(b));
    return a == b;
}
void valid_limits(PortableLayerTimelineLimits limits) {
    if (!limits.payload_bytes || limits.payload_bytes > PortableLayerTimelineLimits::maximum_payload_bytes
        || limits.timeline.max_tracks > LayerTimeline::maximum_tracks
        || limits.timeline.max_samples > LayerTimeline::maximum_samples
        || limits.timeline.max_sequence_segments > LayerTimeline::maximum_sequence_segments)
        throw std::invalid_argument("invalid portable layer timeline limits");
}
bool same_completion(const std::optional<ScriptTag>& a,const std::optional<ScriptTag>& b) {
    if (bool(a) != bool(b)) return false;
    return !a || (a->name == b->name && a->parameters == b->parameters && a->source == b->source
        && a->line == b->line && a->loader_lua_complete == b->loader_lua_complete
        && a->event_handler_command == b->event_handler_command && a->string_charset == b->string_charset);
}
void current_segment(const PortableLayerTweenTrack& track) {
    const LayerTweenRequest* original = nullptr;
    if (track.group) {
        if (track.children.empty() || !track.sequence.empty() || track.segment_index >= track.children.size())
            throw std::invalid_argument("portable layer Queue has no bounded single-source current child");
        const auto& child = track.children[track.segment_index];
        if (track.target != child.target) throw std::invalid_argument("portable layer Queue current target differs from its child");
        original = &child.request;
    } else {
        if (track.sequence.empty()) {
            if (track.segment_index) throw std::invalid_argument("single portable tween has a sequence index");
            return;
        }
        if (track.segment_index >= track.sequence.size()) throw std::invalid_argument("portable tween sequence index exceeds its list");
        original = &track.sequence[track.segment_index];
    }
    const auto& active = track.request; const auto& initial = *original;
    const auto remaining = [](std::int32_t current,std::int32_t total) { return total == -1 ? current == -1 : current >= 0 && current <= total; };
    if (active.property != initial.property || active.ease != initial.ease || active.duration_ms != initial.duration_ms
        || active.delay_ms != initial.delay_ms || active.loop_delay_ms != initial.loop_delay_ms
        || !remaining(active.loop,initial.loop) || !remaining(active.yoyo,initial.yoyo)
        || active.completion_bypass != initial.completion_bypass || active.normalized_alpha != initial.normalized_alpha
        || !same_completion(active.completion,initial.completion))
        throw std::invalid_argument("portable tween active request differs from its owning sequence child");
    const bool normal = same(active.from,initial.from) && same(active.to,initial.to);
    const bool reversed = same(active.from,initial.to) && same(active.to,initial.from);
    if (initial.yoyo == -1 ? !normal && !reversed : (((initial.yoyo - active.yoyo) & 1) ? !reversed : !normal))
        throw std::invalid_argument("portable tween active endpoints differ from actual repeat parity");
}
std::size_t sample_charge(const std::vector<PortableLayerTweenChild>& children) {
    std::size_t maximum = 1, run = 0;
    for (const auto& child : children) {
        if (child.request.completion) { maximum = std::max(maximum,run + 1); run = 0; }
        else ++run;
    }
    return std::max(maximum,run);
}
void validate(const PortableLayerTimelineState& state, PortableLayerTimelineLimits limits) {
    valid_limits(limits);
    if (!state.version || state.version > PortableLayerTimelineState::current_version)
        throw std::invalid_argument("unsupported portable layer timeline version");
    if (state.tracks.size() > limits.timeline.max_tracks)
        throw std::length_error("portable layer timeline track budget exceeded");
    if (state.tracks.empty() && state.clock) throw std::invalid_argument("empty portable layer timeline retains an active clock");
    if (state.version < 4 && (state.retired_registrations || !state.reported_registrations.empty()))
        throw std::invalid_argument("legacy portable layer timeline cannot retain explicit wrapper reports");
    if (state.retired_registrations > LayerTimeline::maximum_registration_memberships
        || state.reported_registrations.size() > LayerTimeline::maximum_registration_owners)
        throw std::length_error("portable layer Queue reported catalog budget exceeded");
    std::set<std::uint64_t> retired_reports;
    std::size_t report_count = 0;
    for (const auto& owner : state.reported_registrations) {
        if (!owner.first || owner.first > portable_layer_detail::maximum_union_ids || owner.second.empty())
            throw std::invalid_argument("portable layer Queue report lacks an actual receiver");
        if (owner.second.size() > LayerTimeline::maximum_registration_memberships - report_count)
            throw std::length_error("portable layer Queue reported membership budget exceeded");
        report_count += owner.second.size(); std::uint64_t previous = 0;
        for (const auto id : owner.second) {
            if (id <= previous || id > state.tracks.size() + state.retired_registrations)
                throw std::invalid_argument("portable layer Queue report IDs are not canonical catalog references");
            previous = id;
            if (id <= state.tracks.size()) {
                if (!state.tracks[static_cast<std::size_t>(id - 1)].registration_phase)
                    throw std::invalid_argument("portable wrapper report names an unregistered activity");
            } else retired_reports.insert(id);
        }
    }
    if (retired_reports.size() != state.retired_registrations)
        throw std::invalid_argument("portable retired Queue catalog contains an unowned identity");
    // A slot can have several independent singles in v5. Sequences/Queues
    // retain their exclusive owned setter domain, including future children.
    std::map<std::pair<PortableSceneNodeId,LayerTweenProperty>,bool> slots;
    std::size_t segments = 0, samples = 0, completion_bytes = 0;
    const auto completion = [&](const LayerTweenRequest& request) {
        if (state.version < 3 && request.normalized_alpha)
            throw std::invalid_argument("legacy layer timeline cannot retain normalized alpha endpoints");
        if (state.version == 1 && (request.completion || request.completion_bypass))
            throw std::invalid_argument("portable layer timeline v1 cannot retain completion state");
        const auto bytes = PortableLayerTimelineAccess::completion_charge(request);
        if (bytes > LayerTimeline::maximum_completion_bytes - completion_bytes)
            throw std::length_error("portable layer timeline completion budget exceeded");
        completion_bytes += bytes;
    };
    for (std::size_t index = 0; index < state.tracks.size(); ++index) {
        const auto& track = state.tracks[index];
        if ((state.version >= 2 && track.id != index + 1) || (state.version == 1 && track.id)
            || !track.target || track.target > portable_layer_detail::maximum_union_ids)
            throw std::invalid_argument("portable layer activity/target IDs are invalid");
        if (state.version == 1 && (track.group || track.paused || track.finishing || track.pause_time || !track.children.empty()))
            throw std::invalid_argument("portable layer timeline v1 cannot retain a Queue phase");
        if (state.version == 1 && track.registration_phase)
            throw std::invalid_argument("portable layer timeline v1 cannot retain registration phase");
        if (state.version >= 2) {
            const bool registered = track.group || (state.version >= 4 && track.sequence.empty());
            if (registered != bool(track.registration_phase))
                throw std::invalid_argument("portable registration phase differs from its actual activity kind");
            if (track.registration_phase) {
                if (*track.registration_phase == LayerTweenRegistrationPhase::reserved) {
                    if (track.start || track.end || track.paused || track.finishing || track.pause_time || track.segment_index)
                        throw std::invalid_argument("reserved portable Queue already executed a child");
                } else if (*track.registration_phase == LayerTweenRegistrationPhase::active) {
                    if (!state.clock && !(track.paused && track.finishing))
                        throw std::invalid_argument("active portable Queue has neither executed clock nor actual Finish barrier");
                } else throw std::invalid_argument("unknown portable Queue registration phase");
            }
        }
        if (!track.group && (track.paused || track.finishing || track.pause_time || !track.children.empty()))
            throw std::invalid_argument("portable single tween contains Queue state");
        if (track.finishing && !track.paused) throw std::invalid_argument("portable Queue has an unpublished Finish phase");
        const auto endpoints = PortableLayerTimelineAccess::endpoints(track.request);
        if (!same(track.display_from,endpoints.first) || !same(track.display_to,endpoints.second))
            throw std::invalid_argument("portable tween raw/display endpoints differ");
        if (!state.clock) {
            if (track.start || track.end || track.pause_time || (track.paused && !track.finishing))
                throw std::invalid_argument("unclocked portable tween has initialized deadlines");
        } else {
            if (track.pause_time > *state.clock) throw std::invalid_argument("portable Queue pause_time is after its owning clock");
            if (!track.start) {
                if (track.end && (*state.clock != 0 || track.request.delay_ms || track.end != track.request.duration_ms))
                    throw std::invalid_argument("portable tween lazy-zero sentinel has inconsistent end/clock");
            } else if (track.end < track.start || track.end - track.start != track.request.duration_ms
                || (!track.paused && *state.clock > track.end && (!track.group || !track.pause_time
                    || track.request.delay_ms > UINT32_MAX - track.pause_time
                    || track.start != track.pause_time + track.request.delay_ms)))
                throw std::invalid_argument("portable tween active deadlines/clock differ");
        }
        const auto count = track.group ? track.children.size() : track.sequence.size();
        if (count > LayerTimeline::maximum_segments_per_sequence || count > limits.timeline.max_sequence_segments - segments)
            throw std::length_error("portable tween whole list budget exceeded");
        segments += count;
        const auto budget = track.group ? sample_charge(track.children) : std::size_t{1};
        if (budget > limits.timeline.max_samples - samples) throw std::length_error("portable timeline whole Queue sample budget exceeded");
        samples += budget;
        std::set<std::pair<PortableSceneNodeId,LayerTweenProperty>> owned;
        if (track.group) {
            for (const auto& child : track.children) {
                if (!child.target || child.target > portable_layer_detail::maximum_union_ids)
                    throw std::invalid_argument("portable Queue child lacks its actual target identity");
                (void)PortableLayerTimelineAccess::endpoints(child.request); completion(child.request);
                owned.emplace(child.target,child.request.property);
            }
            if (track.paused && (!track.request.completion || (!track.finishing
                && (!state.clock || !track.start || track.pause_time <= track.start || track.pause_time < track.end))))
                throw std::invalid_argument("portable Queue pause lacks its actual action endpoint");
        } else {
            completion(track.request); owned.emplace(track.target,track.request.property);
            for (const auto& request : track.sequence) {
                (void)PortableLayerTimelineAccess::endpoints(request);
                if (request.completion || request.completion_bypass || request.property != track.request.property || request.loop < 0 || request.yoyo < 0)
                    throw std::invalid_argument("legacy same-property sequence requires finite action-free segments");
            }
        }
        const bool single = !track.group && track.sequence.empty();
        for (const auto& identity : owned) {
            const auto admitted = slots.emplace(identity,single);
            if (!admitted.second && (state.version < 5 || !single || !admitted.first->second))
                throw std::invalid_argument("portable tween identities overlap an exclusive live activity");
        }
        current_segment(track);
    }
}
template<class Writer> void write_completion(Writer& out,const ScriptTag& tag) {
    out.text(tag.name); out.text(tag.source); out.number(static_cast<std::uint32_t>(tag.line),4);
    out.number(tag.loader_lua_complete,1); out.number(tag.event_handler_command,1);
    out.number(static_cast<std::uint32_t>(tag.string_charset),1);
    out.number(tag.parameters.size(),4);
    for (const auto& field : tag.parameters) { out.text(field.first); out.text(field.second); }
}
ScriptTag read_completion(portable_detail::ValueReader& in) {
    ScriptTag tag; tag.name = in.text(7); tag.source = in.text(1024); tag.line = in.integer();
    tag.loader_lua_complete = in.boolean(); tag.event_handler_command = in.boolean();
    tag.string_charset = static_cast<EngineCharset>(in.number(1));
    if (tag.string_charset != EngineCharset::utf8 && tag.string_charset != EngineCharset::cp932)
        throw std::invalid_argument("portable typed completion has an unsupported string charset");
    if (tag.name != "lytween" || tag.loader_lua_complete) throw std::invalid_argument("portable completion has an unsupported actual producer");
    std::size_t bytes = tag.name.size() + tag.source.size(); const auto fields = in.number(4);
    if (fields > 128) throw std::length_error("portable completion field budget exceeded");
    std::string previous;
    for (std::uint64_t i = 0; i < fields; ++i) {
        auto key = in.text(128); auto value = in.text(16 * 1024);
        if (key.empty() || (i && key <= previous) || std::any_of(key.begin(),key.end(),[](unsigned char c){return c < 32 || c == 127;}))
            throw std::invalid_argument("portable completion keys are not actual canonical fields");
        const auto addition = key.size() + value.size();
        if (addition > 64 * 1024 - bytes) throw std::length_error("portable completion block budget exceeded");
        bytes += addition; previous.assign(key); tag.parameters.emplace(std::string(key),std::string(value));
    }
    return tag;
}
template<class Writer> void write_request(Writer& out, const LayerTweenRequest& request, std::uint32_t version) {
    // Stable enum tokens; validation above rejects every unimplemented curve.
    out.number(static_cast<unsigned>(request.property), 1); out.number(static_cast<unsigned>(request.ease), 1);
    out.scalar(request.from); out.scalar(request.to);
    out.number(request.duration_ms, 4); out.number(request.delay_ms, 4);
    out.number(static_cast<std::uint32_t>(request.loop), 4);
    out.number(static_cast<std::uint32_t>(request.yoyo),4); out.number(request.loop_delay_ms,4);
    if (version >= 2) {
        out.number(bool(request.completion),1); if (request.completion) write_completion(out,*request.completion);
        out.number(request.completion_bypass,1);
    }
    if (version >= 3) out.number(request.normalized_alpha,1);
}
template<class Writer> void write(Writer& out, const PortableLayerTimelineState& state) {
    out.number(state.version, 4); out.number(bool(state.clock), 1);
    if (state.clock) out.number(*state.clock, 4);
    out.number(state.tracks.size(), 4);
    for (const auto& track : state.tracks) {
        out.number(track.target, 8); write_request(out,track.request,state.version);
        out.scalar(track.display_from); out.scalar(track.display_to);
        out.number(track.start, 4); out.number(track.end, 4);
        out.number(track.segment_index, 4); out.number(track.sequence.size(), 4);
        for (const auto& request : track.sequence) write_request(out,request,state.version);
        if (state.version >= 2) {
            out.number(track.id,8); out.number(track.group,1); out.number(track.paused,1); out.number(track.finishing,1); out.number(track.pause_time,4);
            out.number(track.children.size(),4);
            for (const auto& child : track.children) { out.number(child.target,8); write_request(out,child.request,state.version); }
            out.number(bool(track.registration_phase),1);
            if (track.registration_phase) out.number(static_cast<unsigned>(*track.registration_phase),1);
        }
    }
    if (state.version >= 4) {
        out.number(state.retired_registrations, 4); out.number(state.reported_registrations.size(), 4);
        for (const auto& owner : state.reported_registrations) {
            out.number(owner.first, 8); out.number(owner.second.size(), 4);
            for (const auto id : owner.second) out.number(id, 8);
        }
    }
}
LayerTweenRequest read_request(portable_detail::ValueReader& in, std::uint32_t version) {
    LayerTweenRequest request;
    request.property = static_cast<LayerTweenProperty>(in.number(1));
    request.ease = static_cast<LayerTweenEase>(in.number(1));
    request.from = in.scalar(); request.to = in.scalar();
    request.duration_ms = static_cast<std::uint32_t>(in.number(4));
    request.delay_ms = static_cast<std::uint32_t>(in.number(4));
    request.loop = in.integer(); request.yoyo = in.integer();
    request.loop_delay_ms = static_cast<std::uint32_t>(in.number(4));
    if (version >= 2) { if (in.boolean()) request.completion = read_completion(in); request.completion_bypass = in.boolean(); }
    if (version >= 3) request.normalized_alpha = in.boolean();
    return request;
}
} // namespace
PortableLayerTimelineState export_portable_layer_timeline_state(const LayerTimeline& timeline,
    const PortableSceneCaptureBindings& captured, PortableLayerTimelineLimits limits, PortableLayerTimelineCaptureBindings* captured_activity) {
    valid_limits(limits); portable_layer_detail::validate_capture(captured);
    PortableLayerTimelineCaptureBindings activity;
    auto state = PortableLayerTimelineAccess::capture(timeline,captured,&activity);
    portable_layer_timeline_payload_bytes(state,limits);
    if (captured_activity) captured_activity->queues.swap(activity.queues);
    return state;
}
LayerTimelineUpdate prepare_portable_layer_timeline_import(LayerTimeline& target,
    const PortableLayerTimelineState& state, const PortableSceneBindings& bindings, PortableLayerTimelineLimits limits,
    PortableLayerTimelineImportBindings* imported_activity) {
    portable_layer_timeline_payload_bytes(state, limits); portable_layer_detail::validate_bindings(bindings);
    for (const auto& track : state.tracks) {
        portable_layer_detail::fresh_id(bindings,track.target);
        for (const auto& child : track.children) portable_layer_detail::fresh_id(bindings,child.target);
    }
    for (const auto& owner : state.reported_registrations)
        portable_layer_detail::fresh_id(bindings,owner.first);
    return PortableLayerTimelineAccess::stage(target,state,bindings,imported_activity);
}
std::size_t portable_layer_timeline_payload_bytes(const PortableLayerTimelineState& state,
    PortableLayerTimelineLimits limits) {
    validate(state, limits); portable_detail::ValueSize size(limits.payload_bytes); write(size, state); return size.size();
}
std::string encode_portable_layer_timeline_state(const PortableLayerTimelineState& state,
    PortableLayerTimelineLimits limits) {
    portable_detail::ValueWriter writer(portable_layer_timeline_payload_bytes(state, limits));
    write(writer, state); return std::move(writer).finish();
}
PortableLayerTimelineState decode_portable_layer_timeline_state(std::string_view payload,
    PortableLayerTimelineLimits limits) {
    valid_limits(limits);
    if (payload.size() > limits.payload_bytes)
        throw std::length_error("portable layer timeline payload budget exceeded");
    portable_detail::ValueReader in(payload); PortableLayerTimelineState state;
    state.version = static_cast<std::uint32_t>(in.number(4));
    if (!state.version || state.version > PortableLayerTimelineState::current_version)
        throw std::invalid_argument("unsupported portable layer timeline version");
    if (in.boolean()) state.clock = static_cast<std::uint32_t>(in.number(4));
    const auto count = in.number(4);
    if (count > limits.timeline.max_tracks || count > limits.timeline.max_samples)
        throw std::length_error("portable layer timeline track/sample budget exceeded");
    if (count > in.remaining() / 62) throw std::invalid_argument("truncated portable layer timeline tracks");
    state.tracks.reserve(static_cast<std::size_t>(count)); std::size_t segments = 0;
    for (std::uint64_t i = 0; i < count; ++i) {
        PortableLayerTweenTrack track; track.target = in.number(8); track.request = read_request(in,state.version);
        track.display_from = in.scalar(); track.display_to = in.scalar();
        track.start = static_cast<std::uint32_t>(in.number(4)); track.end = static_cast<std::uint32_t>(in.number(4));
        track.segment_index = static_cast<std::uint32_t>(in.number(4)); const auto owned = in.number(4);
        if (owned > LayerTimeline::maximum_segments_per_sequence
            || owned > limits.timeline.max_sequence_segments - segments)
            throw std::length_error("portable tween owned sequence budget exceeded");
        if (owned > in.remaining() / 30) throw std::invalid_argument("truncated portable tween sequence");
        segments += static_cast<std::size_t>(owned); track.sequence.reserve(static_cast<std::size_t>(owned));
        for (std::uint64_t n = 0; n < owned; ++n) track.sequence.push_back(read_request(in,state.version));
        if (state.version >= 2) {
            track.id = in.number(8); track.group = in.boolean(); track.paused = in.boolean(); track.finishing = in.boolean();
            track.pause_time = static_cast<std::uint32_t>(in.number(4)); const auto children = in.number(4);
            if (children > LayerTimeline::maximum_segments_per_sequence || children > limits.timeline.max_sequence_segments - segments)
                throw std::length_error("portable Queue whole child budget exceeded");
            if (children > in.remaining() / 40) throw std::invalid_argument("truncated portable Queue children");
            segments += static_cast<std::size_t>(children); track.children.reserve(static_cast<std::size_t>(children));
            for (std::uint64_t n = 0; n < children; ++n) {
                const auto id = in.number(8); track.children.push_back({id,read_request(in,state.version)});
            }
            if (in.boolean()) track.registration_phase = static_cast<LayerTweenRegistrationPhase>(in.number(1));
        }
        state.tracks.push_back(std::move(track));
    }
    if (state.version >= 4) {
        state.retired_registrations = static_cast<std::uint32_t>(in.number(4));
        const auto owners = in.number(4);
        if (state.retired_registrations > LayerTimeline::maximum_registration_memberships
            || owners > LayerTimeline::maximum_registration_owners)
            throw std::length_error("portable layer Queue reported catalog budget exceeded");
        if (owners > in.remaining() / 20) throw std::invalid_argument("truncated portable wrapper reports");
        std::uint64_t previous = 0; std::size_t total = 0;
        for (std::uint64_t index = 0; index < owners; ++index) {
            const auto owner = in.number(8); const auto count = in.number(4);
            if (owner <= previous || !count) throw std::invalid_argument("portable wrapper reports are not canonical");
            previous = owner;
            if (count > LayerTimeline::maximum_registration_memberships - total)
                throw std::length_error("portable wrapper reported membership budget exceeded");
            if (count > in.remaining() / 8) throw std::invalid_argument("truncated portable reported IDs");
            total += static_cast<std::size_t>(count);
            auto& ids = state.reported_registrations[owner]; ids.reserve(static_cast<std::size_t>(count));
            for (std::uint64_t n = 0; n < count; ++n) ids.push_back(in.number(8));
        }
    }
    if (in.remaining()) throw std::invalid_argument("trailing portable layer timeline payload bytes");
    validate(state, limits); return state;
}
} // namespace selenis
