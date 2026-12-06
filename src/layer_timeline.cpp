// SPDX-License-Identifier: GPL-3.0-or-later
#include "decimal_chars.hpp"
#include "selenis/command_policy.hpp"
#include "selenis/layer_timeline.hpp"
#include "portable_layer_timeline_access.hpp"
#include "portable_layer_identity.hpp"
#include "selenis/general_ease.hpp"
#include <array>
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace selenis {
namespace {
constexpr double scalar_limit = 1e6;
constexpr std::size_t maximum_number_bytes = 16 * 1024;

bool digit(char c) noexcept { return c >= '0' && c <= '9'; }

float number(std::string_view text) {
    if (text.size() > maximum_number_bytes)
        throw std::invalid_argument("layer tween number exceeds text bounds");
    // Rev3294 CommandLytween calls atof for from/to. strtod has the same
    // C-string prefix conversion and zero-on-no-conversion behavior, without
    // atof's undefined overflow result. Keep the existing finite/budget gate.
    const std::string terminated(text);
    const double value = std::strtod(terminated.c_str(), nullptr);
    if (!std::isfinite(value) || std::abs(value) > scalar_limit)
        throw std::invalid_argument("layer tween number outside finite scalar bounds");
    return static_cast<float>(value);
}

std::uint32_t milliseconds(std::string_view text, bool positive) {
    if (command_log_and_return) return static_cast<std::uint32_t>(std::max(positive ? 1 : 0, command_atoi(text)));
    if (text.empty() || text.size() > maximum_number_bytes)
        throw std::invalid_argument("layer tween milliseconds exceed text bounds");
    if (text.front() == '+') text.remove_prefix(1);
    if (text.empty() || !std::all_of(text.begin(), text.end(), digit))
        throw std::invalid_argument("layer tween milliseconds require decimal integer bytes");
    std::uint32_t value = 0;
    const auto parsed = parse_decimal_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()
        || value > std::uint32_t(INT32_MAX) || (positive && value == 0))
        throw std::invalid_argument("layer tween milliseconds outside int32 bounds");
    return value;
}

std::int32_t repetitions(std::string_view text) {
    if (text == "-1") return -1;
    return static_cast<std::int32_t>(milliseconds(text, false));
}

float display_value(LayerTweenProperty property, float value, bool normalized_alpha = false) {
    if (normalized_alpha && property != LayerTweenProperty::alpha)
        throw std::invalid_argument("normalized alpha producer has another setter");
    if (!std::isfinite(value) || std::abs(double(value)) > scalar_limit)
        throw std::invalid_argument("layer tween endpoint outside finite scalar bounds");
    switch (property) {
    case LayerTweenProperty::left:
    case LayerTweenProperty::top:
    case LayerTweenProperty::rotate:
        return value;
    case LayerTweenProperty::xscale:
    case LayerTweenProperty::yscale: {
        return value / 100.0f;
    }
    case LayerTweenProperty::alpha:
        return normalized_alpha ? value : value / 255.0f;
    }
    throw std::invalid_argument("unsupported layer tween property");
}

std::size_t completion_bytes(const ScriptTag& tag) {
    // The runtime has already expanded this block. Bound its owned values
    // without repeating ingress dollar interpretation or Lua line checks.
    if (tag.string_charset != EngineCharset::utf8 && tag.string_charset != EngineCharset::cp932)
        throw std::invalid_argument("layer tween completion has an unsupported owning string charset");
    if (tag.name != "lytween" || tag.source.size() > 1024 || tag.parameters.size() > 128)
        throw std::length_error("layer tween completion metadata exceeds storage bounds");
    std::size_t bytes = tag.name.size() + tag.source.size();
    for (const auto& field : tag.parameters) {
        if (field.first.empty() || field.first.size() > 128 || field.second.size() > 16 * 1024
            || std::any_of(field.first.begin(), field.first.end(), [](unsigned char c) { return c < 32 || c == 127; }))
            throw std::invalid_argument("layer tween completion field exceeds storage bounds");
        const auto addition = field.first.size() + field.second.size();
        if (addition > 64 * 1024 - bytes)
            throw std::length_error("layer tween completion block exceeds 64 KiB");
        bytes += addition;
    }
    if (tag.loader_lua_complete)
        throw std::invalid_argument("layer tween completion cannot own a completed Lua body");
    const auto action = layer_tween_completion_action(tag);
    if (action == LayerTweenCompletionAction::none)
        throw std::invalid_argument("layer tween completion has no selected action");
    if (action == LayerTweenCompletionAction::event
        && !tag.parameters.count("file") && !tag.parameters.count("label")) {
        const auto handler = tag.parameters.find("handler");
        const auto function = tag.parameters.find("function");
        if (handler == tag.parameters.end() || handler->second != "calllua"
            || function == tag.parameters.end() || function->second.empty()
            || function->second.find('\0') != std::string::npos)
            throw std::invalid_argument("layer tween completion requires paired calllua/function fields");
    }
    return bytes + sizeof(ScriptTag)
        + tag.parameters.size() * sizeof(decltype(tag.parameters)::value_type);
}
std::size_t completion_bytes(const std::optional<ScriptTag>& completion) {
    return completion ? completion_bytes(*completion) : 0;
}

// Layer and text saves have different historical selector numbers.
constexpr std::array<GeneralEase, 32> layer_curves{{
    GeneralEase::none, GeneralEase::easeout_quad, GeneralEase::easeout_bounce,
    GeneralEase::easeout_quart, GeneralEase::easein_quart, GeneralEase::easein_quad,
    GeneralEase::easeout_sine, GeneralEase::easeinout_sine, GeneralEase::easeinout_quad,
    GeneralEase::easeout_back, GeneralEase::easeout_cubic, GeneralEase::easein_back,
    GeneralEase::easein_cubic, GeneralEase::easeinout_cubic, GeneralEase::easeinout_quart,
    GeneralEase::easein_quint, GeneralEase::easeout_quint, GeneralEase::easeinout_quint,
    GeneralEase::easein_expo, GeneralEase::easeout_expo, GeneralEase::easeinout_expo,
    GeneralEase::easein_circ, GeneralEase::easeout_circ, GeneralEase::easeinout_circ,
    GeneralEase::easein_sine, GeneralEase::easeinout_back, GeneralEase::easein_elastic,
    GeneralEase::easeout_elastic, GeneralEase::easeinout_elastic, GeneralEase::easein_bounce,
    GeneralEase::easeinout_bounce, GeneralEase::native_default
}};
LayerTweenEase parse_layer_ease(std::string_view name) {
    if (name == "linear") return LayerTweenEase::linear;
    const auto curve = parse_general_ease(name);
    if (curve == GeneralEase::native_default && name != "native_default") {
        if (!command_log_and_return) throw std::invalid_argument("unsupported layer tween ease");
        return LayerTweenEase::linear;
    }
    const auto match = std::find(layer_curves.begin(), layer_curves.end(), curve);
    return static_cast<LayerTweenEase>(match - layer_curves.begin());
}
void validate(const LayerTweenRequest& request) {
    if (static_cast<unsigned>(request.ease) >= layer_curves.size())
        throw std::invalid_argument("unsupported layer tween curve");
    if (request.duration_ms > std::uint32_t(INT32_MAX)
        || request.delay_ms > std::uint32_t(INT32_MAX)
        || request.loop_delay_ms > std::uint32_t(INT32_MAX))
        throw std::invalid_argument("layer tween requires nonnegative int32 duration and delays");
    if (request.loop < -1 || request.yoyo < -1 || (request.loop && request.yoyo))
        throw std::invalid_argument("layer tween requires exclusive loop or yoyo counts of -1 or greater");
    (void)display_value(request.property, request.from, request.normalized_alpha);
    (void)display_value(request.property, request.to, request.normalized_alpha);
    (void)completion_bytes(request.completion);
}

float interpolate(float from, float to, std::uint32_t elapsed,
                  std::uint32_t duration, LayerTweenEase ease) {
    const auto curve = layer_curves[static_cast<unsigned>(ease)];
    return static_cast<float>(evaluate_general_ease(curve, elapsed, from, double(to) - from, duration));
}

LayerTimelineLimits checked(LayerTimelineLimits limits) {
    if (limits.max_tracks > LayerTimeline::maximum_tracks
        || limits.max_samples > LayerTimeline::maximum_samples
        || limits.max_sequence_segments > LayerTimeline::maximum_sequence_segments)
        throw std::invalid_argument("layer timeline limits exceed absolute bounds");
    return limits;
}

template<class Children, class HasAction>
std::size_t group_sample_charge(const Children& children, HasAction has_action) noexcept {
    // Finish emits a run of no-action endpoints and the following action's
    // endpoint before pausing. Natural advance may emit a no-action endpoint
    // and the next from; the same charge covers that boundary as well.
    std::size_t charge = 1, run = 0;
    for (const auto& child : children) {
        if (has_action(child)) {
            charge = std::max(charge, run + 1);
            run = 0;
        } else ++run;
    }
    return std::max(charge, run);
}
} // namespace

LayerTweenCompletionAction layer_tween_completion_action(const ScriptTag& tag) {
    const auto enabled = [&](const char* key) {
        const auto field = tag.parameters.find(key);
        return field != tag.parameters.end() && field->second != "0";
    };
    // E-39: these string switches select one native callback slot. Empty,
    // "00" and embedded-NUL values are enabled; only the exact byte "0" is not.
    if (enabled("sync")) return LayerTweenCompletionAction::release_sync;
    if (enabled("delete")) return LayerTweenCompletionAction::delete_target;
    if (tag.parameters.count("file") || tag.parameters.count("label")
        || tag.parameters.count("function") || tag.parameters.count("handler"))
        return LayerTweenCompletionAction::event;
    return LayerTweenCompletionAction::none;
}

LayerTweenRequest prepare_layer_tween_request(const ScriptTag& tag, bool completion_bypass) {
    if (tag.name != "lytween") throw std::invalid_argument("layer tween requires exact lytween command");
    LayerTweenRequest request;
    const auto parameter = tag.parameters.find("param");
    if (parameter == tag.parameters.end()) throw std::invalid_argument("layer tween requires param");
    const auto& property = parameter->second;
    if (property == "left") request.property = LayerTweenProperty::left;
    else if (property == "top") request.property = LayerTweenProperty::top;
    else if (property == "xscale") request.property = LayerTweenProperty::xscale;
    else if (property == "yscale") request.property = LayerTweenProperty::yscale;
    else if (property == "alpha") request.property = LayerTweenProperty::alpha;
    else if (property == "rotate") request.property = LayerTweenProperty::rotate;
    else throw std::invalid_argument("unsupported layer tween param");
    for (const auto& field : tag.parameters) {
        const auto& name = field.first;
        if (name == "from") request.from = number(field.second);
        else if (name == "to") request.to = number(field.second);
        else if (name == "delay") request.delay_ms = milliseconds(field.second, false);
        else if (name == "ease") request.ease = parse_layer_ease(field.second);
        else if (name == "loopdelay") request.loop_delay_ms = milliseconds(field.second, false);
        else if (name == "function" || name == "handler" || name == "sync" || name == "delete"
                 || name == "file" || name == "label" || name == "call") {
            /* The selected completion slot owns the whole block below. */
        } else if (name != "id" && name != "param" && name != "time" && name != "msec"
                   && name != "loop" && name != "repeat" && name != "yoyo" && name != "no"
                   && name != "x" && name != "y" && name != "zoom" && name != "sys" && name != "eq"
                   && name != "alpha" && name != "rotate" && name != "xscale" && name != "yscale")
            { if (!command_log_and_return) throw std::invalid_argument("unsupported layer tween field"); }
    }
    auto duration = tag.parameters.find("time");
    if (duration == tag.parameters.end()) duration = tag.parameters.find("msec");
    if (duration != tag.parameters.end()) request.duration_ms = milliseconds(duration->second, false);
    auto loop = tag.parameters.find("loop");
    if (loop == tag.parameters.end()) loop = tag.parameters.find("repeat");
    if (loop != tag.parameters.end()) request.loop = repetitions(loop->second);
    else if (const auto yoyo = tag.parameters.find("yoyo"); yoyo != tag.parameters.end())
        request.yoyo = repetitions(yoyo->second);
    if (layer_tween_completion_action(tag) != LayerTweenCompletionAction::none) {
        // Bound the complete expanded block before copying any owning map.
        (void)completion_bytes(tag);
        request.completion = tag;
        request.completion_bypass = completion_bypass;
    }
    validate(request);
    return request;
}

struct LayerTimeline::Impl {
    struct Segment {
        LayerTweenRequest request;
        float display_from, display_to;
        SceneNodeId target = scene_root;
        std::shared_ptr<const ScriptTag> completion;
    };
    struct Track {
        SceneNodeId target;
        LayerTweenRequest request;
        float display_from, display_to;
        std::uint32_t start = 0, end = 0;
        std::shared_ptr<const std::vector<Segment>> sequence;
        std::size_t segment_index = 0;
        bool finished = false;
        std::shared_ptr<const ScriptTag> completion = {};
        bool group = false;
        std::uint64_t queue_id = 0, authority = 0;
        bool paused = false, finishing = false;
        std::uint32_t pause_time = 0;
        LayerTweenRegistrationPhase registration_phase = LayerTweenRegistrationPhase::reserved;
    };
    explicit Impl(LayerTimelineLimits value) : limits(value), thread(std::this_thread::get_id()) {}
    LayerTimelineLimits limits;
    const std::thread::id thread;
    std::vector<Track> tracks;
    std::optional<std::uint32_t> clock;
    bool reserved = false;
    using Reports = std::map<SceneNodeId, std::set<std::uint32_t>>;
    // Immutable between receiver edits: ordinary ticks share this catalog.
    std::shared_ptr<const Reports> reports = std::make_shared<const Reports>();
    // Project-declared footprint: tree links/color/alignment and a shared
    // control allowance are charged, without claiming allocator or RSS bounds.
    static constexpr std::size_t report_control_bytes = 4 * sizeof(void*);
    static constexpr std::size_t report_node_bytes(std::size_t payload) noexcept {
        constexpr auto alignment = alignof(std::max_align_t);
        return (payload + 4 * sizeof(void*) + alignment - 1) / alignment * alignment;
    }
    static void add_report_bytes(std::size_t& bytes, std::size_t count, std::size_t width = 1) {
        if (count > (std::numeric_limits<std::size_t>::max() - bytes) / width)
            throw std::length_error("layer Queue declared metadata extent overflow");
        bytes += count * width;
    }
    static std::size_t report_memberships(const Reports& value) {
        std::size_t count = 0;
        for (const auto& row : value) add_report_bytes(count, row.second.size());
        return count;
    }
    static std::size_t report_storage_bytes(const Reports& value) {
        std::size_t bytes = sizeof(Reports) + report_control_bytes;
        add_report_bytes(bytes, value.size(), report_node_bytes(sizeof(Reports::value_type)));
        add_report_bytes(bytes, report_memberships(value), report_node_bytes(sizeof(std::uint32_t)));
        return bytes;
    }
    std::uint64_t next_queue_id = 1; // Wider high-water sentinel; issued IDs are uint32.
    static void validate_reports(const Reports& value) {
        if (value.size() > maximum_registration_owners)
            throw std::length_error("layer Queue reported owner budget exceeded");
        std::size_t count = 0;
        for (const auto& row : value) {
            if (!row.first || row.second.empty())
                throw std::logic_error("layer Queue report lacks an actual receiver or ID");
            if (row.second.size() > maximum_registration_memberships - count)
                throw std::length_error("layer Queue reported membership budget exceeded");
            count += row.second.size();
            if (!*row.second.begin()) throw std::logic_error("layer Queue report contains zero ID");
        }
    }
    std::shared_ptr<const unsigned char> continuation_owner = std::make_shared<const unsigned char>(0);
    static void advance(Track& track, std::uint32_t now,
                        std::vector<LayerTweenSample>& samples, std::size_t limit);
    static void finish_group(Track& track, std::vector<LayerTweenSample>& samples, std::size_t limit);
    void require_sample_budget(std::size_t addition, const std::vector<Track>* candidates = nullptr) const {
        if (addition > limits.max_samples)
            throw std::length_error("layer timeline admission exceeds sample budget");
        for (const auto& track : candidates ? *candidates : tracks) {
            const auto charge = track.group
                ? group_sample_charge(*track.sequence, [](const auto& child) { return bool(child.completion); })
                : std::size_t{1};
            if (charge > limits.max_samples - addition)
                throw std::length_error("layer timeline aggregate sample budget exceeded");
            addition += charge;
        }
    }
};

struct LayerTimelineUpdate::Data {
    std::shared_ptr<LayerTimeline::Impl> owner;
    std::vector<LayerTimeline::Impl::Track> tracks;
    std::vector<LayerTweenSample> samples;
    std::optional<std::uint32_t> clock;
    bool owns_reservation = false;
    std::optional<std::uint64_t> next_queue_id;
    std::optional<std::uint64_t> created_registration;
    std::shared_ptr<const LayerTimeline::Impl::Reports> reports;
    ~Data() {
        if (owns_reservation) owner->reserved = false;
    }
};

LayerTimelineUpdate LayerTimeline::stage_rollback() const {
    require_idle();
    LayerTimelineUpdate result;
    result.data_ = std::make_unique<LayerTimelineUpdate::Data>();
    result.data_->owner = impl_;
    result.data_->tracks = impl_->tracks;
    result.data_->clock = impl_->clock;
    result.data_->reports = impl_->reports;
    return result;
}
void LayerTimeline::rollback(LayerTimelineUpdate&& state) noexcept {
    auto& saved = state.data_;
    if (!saved || saved->owner != impl_ || saved->owns_reservation || impl_->reserved || !saved->reports)
        std::terminate();
    impl_->tracks.swap(saved->tracks);
    impl_->clock.swap(saved->clock);
    impl_->reports.swap(saved->reports);
    // Keep the allocation high-water mark so a leaked candidate ID stays stale.
    saved->owner.reset();
}

std::pair<float, float> PortableLayerTimelineAccess::endpoints(const LayerTweenRequest& request) {
    validate(request);
    return {display_value(request.property,request.from,request.normalized_alpha),display_value(request.property,request.to,request.normalized_alpha)};
}
std::size_t PortableLayerTimelineAccess::completion_charge(const LayerTweenRequest& request) {
    return completion_bytes(request.completion);
}
PortableLayerTimelineState PortableLayerTimelineAccess::capture(const LayerTimeline& timeline,
        const PortableSceneCaptureBindings& captured, PortableLayerTimelineCaptureBindings* captured_activity) {
    timeline.require_idle();
    PortableLayerTimelineState state; state.version = 2; state.clock = timeline.impl_->clock;
    PortableLayerTimelineCaptureBindings activity;
    std::set<std::pair<SceneNodeId,LayerTweenProperty>> single_setters;
    state.tracks.reserve(timeline.impl_->tracks.size());
    for (const auto& live : timeline.impl_->tracks) {
        if (live.finished) throw std::logic_error("live layer timeline retains a retired track");
        PortableLayerTweenTrack track; track.id = state.tracks.size() + 1;
        track.target = portable_layer_detail::captured_id(captured,live.target,"timeline target");
        track.request = live.request; if (live.completion) track.request.completion = *live.completion;
        track.display_from = live.display_from; track.display_to = live.display_to;
        track.start = live.start; track.end = live.end;
        track.segment_index = static_cast<std::uint32_t>(live.segment_index);
        track.group = live.group; track.paused = live.paused; track.finishing = live.finishing; track.pause_time = live.pause_time;
        if (live.queue_id) {
            track.registration_phase = live.registration_phase;
            if (!live.group) state.version = std::max(state.version,std::uint32_t{4});
        }
        if (!live.sequence && !single_setters.emplace(live.target,live.request.property).second)
            state.version = 5; // Ordered independent writers require this capability.
        if (live.sequence) {
            for (const auto& segment : *live.sequence) {
                auto request = segment.request; if (segment.completion) request.completion = *segment.completion;
                if (live.group) track.children.push_back({portable_layer_detail::captured_id(captured,segment.target,"timeline child"),std::move(request)});
                else track.sequence.push_back(std::move(request));
            }
        }
        if ((live.group || !live.sequence) && !live.queue_id)
            throw std::logic_error("live registered layer activity lacks its owning identity");
        if (live.queue_id && !activity.queues.emplace(live.queue_id,track.id).second)
            throw std::logic_error("live registered layer activities share one global identity");
        if (track.request.normalized_alpha
            || std::any_of(track.sequence.begin(), track.sequence.end(), [](const auto& v){ return v.normalized_alpha; })
            || std::any_of(track.children.begin(), track.children.end(), [](const auto& v){ return v.request.normalized_alpha; }))
            state.version = std::max(state.version, std::uint32_t{3});
        state.tracks.push_back(std::move(track));
    }
    LayerTimeline::Impl::Reports implicit;
    for (const auto& track : timeline.impl_->tracks) if (track.queue_id) {
        if (track.group) for (const auto& child : *track.sequence)
            implicit[child.target].insert(static_cast<std::uint32_t>(track.queue_id));
        else implicit[track.target].insert(static_cast<std::uint32_t>(track.queue_id));
    }
    if (state.version >= 4 || implicit != *timeline.impl_->reports) {
        state.version = std::max(state.version,std::uint32_t{4});
        std::set<std::uint32_t> retired;
        for (const auto& owner : *timeline.impl_->reports)
            for (const auto id : owner.second) if (!activity.queues.count(id)) retired.insert(id);
        state.retired_registrations = static_cast<std::uint32_t>(retired.size());
        std::uint64_t id = state.tracks.size();
        for (const auto live : retired) activity.queues.emplace(live, ++id);
        for (const auto& owner : *timeline.impl_->reports) {
            auto& reports = state.reported_registrations[portable_layer_detail::captured_id(captured, owner.first, "timeline report")];
            for (const auto live : owner.second) reports.push_back(activity.queues.at(live));
            std::sort(reports.begin(), reports.end());
        }
    }
    if (captured_activity) captured_activity->queues.swap(activity.queues);
    return state;
}
LayerTimelineUpdate PortableLayerTimelineAccess::stage(LayerTimeline& target,
        const PortableLayerTimelineState& state, const PortableSceneBindings& bindings,
        PortableLayerTimelineImportBindings* imported_activity) {
    target.require_idle();
    PortableLayerTimelineLimits limits; limits.timeline = target.impl_->limits;
    portable_layer_timeline_payload_bytes(state,limits);
    portable_layer_detail::validate_bindings(bindings);
    auto data = std::make_unique<LayerTimelineUpdate::Data>();
    data->clock = state.clock; data->tracks.reserve(state.tracks.size());
    auto next_queue_id = target.impl_->next_queue_id;
    PortableLayerTimelineImportBindings activity;
    for (const auto& saved : state.tracks) {
        std::shared_ptr<const std::vector<LayerTimeline::Impl::Segment>> sequence;
        if (!saved.sequence.empty() || saved.group) {
            auto values = std::make_shared<std::vector<LayerTimeline::Impl::Segment>>();
            const auto append = [&](SceneNodeId id,const LayerTweenRequest& request) {
                const auto display = endpoints(request); auto copy = request;
                auto completion = copy.completion ? std::make_shared<const ScriptTag>(std::move(*copy.completion)) : std::shared_ptr<const ScriptTag>{};
                copy.completion.reset();
                values->push_back({std::move(copy),display.first,display.second,id,std::move(completion)});
            };
            if (saved.group) {
                values->reserve(saved.children.size());
                for (const auto& child : saved.children) append(portable_layer_detail::fresh_id(bindings,child.target),child.request);
            } else {
                values->reserve(saved.sequence.size());
                for (const auto& request : saved.sequence) append(scene_root,request);
            }
            sequence = std::move(values);
        }
        auto request = saved.request;
        auto completion = saved.group ? (*sequence)[saved.segment_index].completion
            : (request.completion ? std::make_shared<const ScriptTag>(std::move(*request.completion))
                                  : std::shared_ptr<const ScriptTag>{});
        request.completion.reset();
        LayerTimeline::Impl::Track track{portable_layer_detail::fresh_id(bindings,saved.target),std::move(request),
            saved.display_from,saved.display_to,saved.start,saved.end,std::move(sequence),saved.segment_index,false,
            std::move(completion),saved.group};
        const bool registered = bool(saved.registration_phase)
            || (state.version < 4 && !saved.group && saved.sequence.empty());
        if (registered) {
            if (next_queue_id > UINT32_MAX) throw std::overflow_error("portable layer activity uint32 identity exhausted");
            track.queue_id = next_queue_id++;
            // Legacy bytes have no single registration phase. Migration creates
            // a fresh ID, treating initialized deadlines as active and an
            // otherwise uninitialized single as reserved. New v4 never guesses.
            track.registration_phase = saved.registration_phase.value_or(
                saved.start || saved.end ? LayerTweenRegistrationPhase::active : LayerTweenRegistrationPhase::reserved);
            activity.queues.emplace(state.version >= 2 ? saved.id : data->tracks.size() + 1, track.queue_id);
        }
        if (saved.group) {
            track.authority = 1;
            track.paused = saved.paused; track.finishing = saved.finishing; track.pause_time = saved.pause_time;
            if (saved.paused) {
                activity.continuations.emplace(saved.id,target.continuation(track.queue_id,track.authority));
                activity.actions.emplace(saved.id,track.completion);
            }
        }
        data->tracks.push_back(std::move(track));
    }
    auto reports = std::make_shared<LayerTimeline::Impl::Reports>();
    if (state.version >= 4) {
        for (std::uint64_t index = 1; index <= state.retired_registrations; ++index) {
            if (next_queue_id > UINT32_MAX) throw std::overflow_error("portable retired Queue uint32 identity exhausted");
            activity.queues.emplace(state.tracks.size() + index, next_queue_id++);
        }
        for (const auto& owner : state.reported_registrations) {
            auto& ids = (*reports)[portable_layer_detail::fresh_id(bindings, owner.first)];
            for (const auto id : owner.second) ids.insert(static_cast<std::uint32_t>(activity.queues.at(id)));
        }
    } else {
        for (const auto& track : data->tracks) if (track.queue_id) {
            if (track.group) for (const auto& child : *track.sequence)
                (*reports)[child.target].insert(static_cast<std::uint32_t>(track.queue_id));
            else (*reports)[track.target].insert(static_cast<std::uint32_t>(track.queue_id));
        }
    }
    LayerTimeline::Impl::validate_reports(*reports); data->reports = std::move(reports);
    data->next_queue_id = next_queue_id;
    auto update = target.reserve(std::move(data));
    if (imported_activity) {
        imported_activity->continuations.swap(activity.continuations);
        imported_activity->queues.swap(activity.queues);
        imported_activity->actions.swap(activity.actions);
    }
    return update;
}

LayerTimelineUpdate::LayerTimelineUpdate() = default;
LayerTimelineUpdate::~LayerTimelineUpdate() = default;
LayerTimelineUpdate::LayerTimelineUpdate(LayerTimelineUpdate&&) noexcept = default;
LayerTimelineUpdate& LayerTimelineUpdate::operator=(LayerTimelineUpdate&&) noexcept = default;
bool LayerTimelineUpdate::valid() const noexcept { return bool(data_); }
const std::vector<LayerTweenSample>& LayerTimelineUpdate::samples() const noexcept {
    static const std::vector<LayerTweenSample> empty;
    return data_ ? data_->samples : empty;
}
std::optional<std::uint64_t> LayerTimelineUpdate::created_registration() const noexcept {
    return data_ ? data_->created_registration : std::nullopt;
}
bool LayerTimelineUpdate::owns_target(SceneNodeId target) const noexcept {
    if (!data_) return false;
    for (const auto& track : data_->tracks) {
        if (track.target == target) return true;
        if (track.group) for (const auto& child : *track.sequence)
            if (child.target == target) return true;
    }
    if (data_->reports) {
        const auto report = data_->reports->find(target);
        if (report != data_->reports->end())
            for (const auto& track : data_->tracks)
                if (track.queue_id && !track.finished
                    && report->second.count(static_cast<std::uint32_t>(track.queue_id))) return true;
    }
    return false;
}

LayerTimeline::LayerTimeline(LayerTimelineLimits limits)
    : impl_(std::make_shared<Impl>(checked(limits))) {}
LayerTimeline::~LayerTimeline() = default;
void LayerTimeline::require_thread() const {
    if (std::this_thread::get_id() != impl_->thread)
        throw std::logic_error("layer timeline requires its construction thread");
}
void LayerTimeline::require_idle() const {
    require_thread();
    if (impl_->reserved) throw std::logic_error("layer timeline already has a staged update");
}
LayerTimelineUpdate LayerTimeline::reserve(std::unique_ptr<LayerTimelineUpdate::Data> data) {
    LayerTimelineUpdate result;
    data->owner = impl_;
    if (!data->next_queue_id) data->next_queue_id = impl_->next_queue_id;
    if (!data->reports) data->reports = impl_->reports;
    data->owns_reservation = true;
    impl_->reserved = true;
    result.data_ = std::move(data);
    return result;
}

LayerTimelineUpdate LayerTimeline::stage_schedule(SceneNodeId target, const LayerTweenRequest& request) {
    require_idle();
    auto retained_tracks = impl_->tracks;
    if (command_log_and_return) {
        retained_tracks.erase(std::remove_if(retained_tracks.begin(), retained_tracks.end(), [&](const auto& track) {
            const auto matches = [&](SceneNodeId owner, LayerTweenProperty property) {
                if (track.target == owner && track.request.property == property) return true;
                if (track.group) for (const auto& child : *track.sequence)
                    if (child.target == owner && child.request.property == property) return true;
                return false;
            };
            return matches(target, request.property);
        }), retained_tracks.end());
    }
    if (target == scene_root) throw std::invalid_argument("layer tween requires an actual target identity");
    validate(request);
    if (std::any_of(retained_tracks.begin(), retained_tracks.end(), [&](const auto& track) {
            if (track.sequence && track.target == target && track.request.property == request.property) return true;
            if (track.group) for (const auto& child : *track.sequence)
                if (child.target == target && child.request.property == request.property) return true;
            return false;
        }))
        throw std::invalid_argument("single layer tween overlaps an owned sequence setter");
    if (retained_tracks.size() >= impl_->limits.max_tracks)
        throw std::length_error("layer tween schedule exceeds track budget");
    if (impl_->next_queue_id > UINT32_MAX)
        throw std::overflow_error("layer Tween uint32 registration identity exhausted");
    impl_->require_sample_budget(1, &retained_tracks);
    auto charged = completion_bytes(request.completion);
    for (const auto& track : retained_tracks) {
        auto bytes = track.completion ? completion_bytes(*track.completion) : 0;
        if (track.group) {
            bytes = 0;
            for (const auto& child : *track.sequence)
                if (child.completion) bytes += completion_bytes(*child.completion);
        }
        if (bytes > maximum_completion_bytes - charged)
            throw std::length_error("layer timeline completion block budget exceeded");
        charged += bytes;
    }
    auto data = std::make_unique<LayerTimelineUpdate::Data>();
    data->tracks = retained_tracks;
    data->clock = impl_->clock;
    const float from = display_value(request.property, request.from, request.normalized_alpha);
    const float to = display_value(request.property, request.to, request.normalized_alpha);
    // One admission copy freezes caller-owned metadata. Per-frame track copies
    // retain only this immutable shared block, never copy its string/map values.
    auto admitted = request;
    auto completion = admitted.completion
        ? std::make_shared<const ScriptTag>(std::move(*admitted.completion))
        : std::shared_ptr<const ScriptTag>{};
    admitted.completion.reset();
    data->tracks.push_back({target, std::move(admitted), from, to, 0, 0, {}, 0, false,
        std::move(completion)});
    // Outside an actual Queue, the native wrapper reports this Tween itself.
    // It remains one ordinary Track; it has no Queue child/action barrier.
    data->tracks.back().queue_id = impl_->next_queue_id;
    data->created_registration = impl_->next_queue_id;
    data->next_queue_id = impl_->next_queue_id + 1;
    auto reports = std::make_shared<Impl::Reports>(*impl_->reports);
    (*reports)[target].insert(static_cast<std::uint32_t>(impl_->next_queue_id));
    Impl::validate_reports(*reports); data->reports = std::move(reports);
    data->samples.push_back({target, request.property, request.from, from, false});
    return reserve(std::move(data));
}

LayerTimelineUpdate LayerTimeline::stage_schedule_group(const std::vector<LayerTweenChild>& children) {
    require_idle();
    auto retained_tracks = impl_->tracks;
    if (command_log_and_return) {
        retained_tracks.erase(std::remove_if(retained_tracks.begin(), retained_tracks.end(), [&](const auto& track) {
            const auto matches = [&](SceneNodeId owner, LayerTweenProperty property) {
                if (track.target == owner && track.request.property == property) return true;
                if (track.group) for (const auto& child : *track.sequence)
                    if (child.target == owner && child.request.property == property) return true;
                return false;
            };
            return std::any_of(children.begin(), children.end(), [&](const auto& child) { return matches(child.target, child.request.property); });
        }), retained_tracks.end());
    }
    if (impl_->next_queue_id > UINT32_MAX)
        throw std::overflow_error("layer Queue uint32 identity exhausted");
    if (children.empty()) throw std::invalid_argument("layer tween group requires children");
    if (children.size() > maximum_segments_per_sequence
        || children.size() > impl_->limits.max_sequence_segments)
        throw std::length_error("layer tween group exceeds child budget");
    if (retained_tracks.size() >= impl_->limits.max_tracks)
        throw std::length_error("layer tween group exceeds track budget");
    std::size_t segments = children.size(), charged = 0;
    for (const auto& track : retained_tracks) {
        if (track.sequence) segments += track.sequence->size();
        if (track.group) {
            for (const auto& child : *track.sequence)
                if (child.completion) charged += completion_bytes(*child.completion);
        } else if (track.completion) charged += completion_bytes(*track.completion);
    }
    if (segments > impl_->limits.max_sequence_segments)
        throw std::length_error("layer tween groups exceed aggregate child budget");
    for (const auto& child : children) {
        if (child.target == scene_root) throw std::invalid_argument("layer tween group requires actual identities");
        validate(child.request);
        const auto bytes = completion_bytes(child.request.completion);
        if (bytes > maximum_completion_bytes - charged)
            throw std::length_error("layer tween group completion budget exceeded");
        charged += bytes;
        for (const auto& track : retained_tracks) {
            const auto overlaps = [&](SceneNodeId target, const LayerTweenRequest& request) {
                return target == child.target && request.property == child.request.property;
            };
            if (overlaps(track.target, track.request))
                throw std::invalid_argument("layer tween group overlaps an active setter");
            if (track.group) for (const auto& retained : *track.sequence)
                if (overlaps(retained.target, retained.request))
                    throw std::invalid_argument("layer tween group overlaps an owned setter");
        }
    }
    impl_->require_sample_budget(group_sample_charge(children,
        [](const auto& child) { return bool(child.request.completion); }), &retained_tracks);
    auto owned = std::make_shared<std::vector<Impl::Segment>>();
    owned->reserve(children.size());
    for (const auto& child : children) {
        auto request = child.request;
        auto completion = request.completion
            ? std::make_shared<const ScriptTag>(std::move(*request.completion))
            : std::shared_ptr<const ScriptTag>{};
        request.completion.reset();
        owned->push_back({std::move(request), display_value(child.request.property, child.request.from, child.request.normalized_alpha),
            display_value(child.request.property, child.request.to, child.request.normalized_alpha), child.target, std::move(completion)});
    }
    auto data = std::make_unique<LayerTimelineUpdate::Data>();
    data->tracks = retained_tracks;
    data->clock = impl_->clock;
    const auto& first = owned->front();
    data->tracks.push_back({first.target, first.request, first.display_from, first.display_to,
        0, 0, owned, 0, false, first.completion, true});
    data->tracks.back().queue_id = impl_->next_queue_id;
    data->tracks.back().authority = 1;
    data->created_registration = impl_->next_queue_id;
    data->next_queue_id = impl_->next_queue_id + 1;
    auto reports = std::make_shared<Impl::Reports>(*impl_->reports);
    for (const auto& child : children)
        (*reports)[child.target].insert(static_cast<std::uint32_t>(impl_->next_queue_id));
    Impl::validate_reports(*reports); data->reports = std::move(reports);
    data->samples.push_back({first.target, first.request.property, first.request.from, first.display_from, false});
    if (data->samples.size() > impl_->limits.max_samples)
        throw std::length_error("layer tween group exceeds admission sample budget");
    return reserve(std::move(data));
}

LayerTimelineUpdate LayerTimeline::stage_schedule_sequence(
    SceneNodeId target, const std::vector<LayerTweenRequest>& requests) {
    require_idle();
    auto retained_tracks = impl_->tracks;
    if (command_log_and_return) {
        retained_tracks.erase(std::remove_if(retained_tracks.begin(), retained_tracks.end(), [&](const auto& track) {
            const auto matches = [&](SceneNodeId owner, LayerTweenProperty property) {
                if (track.target == owner && track.request.property == property) return true;
                if (track.group) for (const auto& child : *track.sequence)
                    if (child.target == owner && child.request.property == property) return true;
                return false;
            };
            return (!requests.empty() && matches(target, requests.front().property));
        }), retained_tracks.end());
    }
    if (target == scene_root)
        throw std::invalid_argument("layer tween sequence requires an actual target identity");
    if (requests.empty()) throw std::invalid_argument("layer tween sequence requires a nonempty list");
    if (requests.size() > maximum_segments_per_sequence
        || requests.size() > impl_->limits.max_sequence_segments)
        throw std::length_error("layer tween sequence exceeds segment budget");
    const auto property = requests.front().property;
    for (const auto& request : requests) {
        validate(request);
        if (request.property != property)
            throw std::invalid_argument("layer tween sequence requires one property");
        if (request.loop < 0 || request.yoyo < 0)
            throw std::invalid_argument("layer tween sequence requires finite segments");
        if (request.completion)
            throw std::invalid_argument("layer tween sequence completion blocks are unsupported");
    }
    std::size_t retained_segments = 0;
    for (const auto& track : retained_tracks) {
        if (track.target == target && track.request.property == property)
            throw std::invalid_argument("overlapping same-target same-property tween is not established");
        if (track.group) for (const auto& child : *track.sequence)
            if (child.target == target && child.request.property == property)
                throw std::invalid_argument("sequence overlaps an owned group setter");
        if (track.sequence) retained_segments += track.sequence->size();
    }
    if (retained_segments > impl_->limits.max_sequence_segments - requests.size())
        throw std::length_error("layer timeline owned sequences exceed segment budget");
    if (retained_tracks.size() >= impl_->limits.max_tracks)
        throw std::length_error("layer timeline sequence exceeds active track budget");
    impl_->require_sample_budget(1, &retained_tracks);

    auto segments = std::make_shared<std::vector<Impl::Segment>>();
    segments->reserve(requests.size());
    for (const auto& request : requests)
        segments->push_back({request, display_value(property, request.from, request.normalized_alpha), display_value(property, request.to, request.normalized_alpha)});
    auto data = std::make_unique<LayerTimelineUpdate::Data>();
    data->tracks = retained_tracks;
    data->clock = impl_->clock;
    const auto& first = segments->front();
    data->tracks.push_back({target, first.request, first.display_from, first.display_to,
                            0, 0, std::move(segments), 0, false});
    data->samples.push_back({target, property, first.request.from, first.display_from, false});
    return reserve(std::move(data));
}

void LayerTimeline::Impl::advance(Track& track, std::uint32_t now,
    std::vector<LayerTweenSample>& samples, std::size_t limit) {
    track.registration_phase = LayerTweenRegistrationPhase::active;
    for (std::size_t visited = 0; ; ++visited) {
        if (visited >= maximum_segments_per_sequence)
            throw std::logic_error("layer tween sequence traversal exceeds admitted bound");
        auto& request = track.request;
        if (track.start == 0) {
            if (request.delay_ms > UINT32_MAX - now)
                throw std::invalid_argument("layer tween delay deadline wraps uint32 clock");
            track.start = now + request.delay_ms;
            if (request.duration_ms > UINT32_MAX - track.start)
                throw std::invalid_argument("layer tween duration deadline wraps uint32 clock");
            track.end = track.start + request.duration_ms;
        }
        bool completed = now > track.start && now >= track.end;
        if (completed && (request.loop || request.yoyo)) {
            // The pinned manager restarts once per Execute. A late frame at least
            // one duration beyond end anchors at now instead of replaying cycles.
            // Zero duration also restarts at now and holds from without division.
            const auto base = now - track.end < request.duration_ms ? track.end : now;
            if (request.loop_delay_ms > UINT32_MAX - base
                || request.duration_ms > UINT32_MAX - base - request.loop_delay_ms)
                throw std::invalid_argument("layer tween repeat deadline wraps uint32 clock");
            track.start = base + request.loop_delay_ms;
            track.end = track.start + request.duration_ms;
            if (request.loop) {
                if (request.loop > 0) --request.loop;
            } else {
                if (request.yoyo > 0) --request.yoyo;
                std::swap(request.from, request.to);
                std::swap(track.display_from, track.display_to);
            }
            completed = false;
        }
        float value = request.from, normalized = track.display_from;
        if (completed) {
            value = request.to;
            normalized = track.display_to;
        } else if (now > track.start) {
            const auto elapsed = now - track.start;
            value = interpolate(request.from, request.to, elapsed, request.duration_ms, request.ease);
            normalized = interpolate(track.display_from, track.display_to, elapsed, request.duration_ms, request.ease);
        }
        const bool next_segment = completed && track.sequence
            && track.segment_index + 1 < track.sequence->size();
        if (completed && track.group && track.completion) {
            if (samples.size() >= limit) throw std::length_error("Queue action endpoint exceeds sample budget");
            if (track.authority == UINT64_MAX) throw std::overflow_error("Queue authority exhausted");
            samples.push_back({track.target, request.property, value, normalized, true,
                track.completion, request.completion_bypass});
            ++track.authority;
            track.paused = true;
            track.finishing = false;
            track.pause_time = now;
            return;
        }
        if (next_segment) {
            if (track.group) {
                if (samples.size() >= limit)
                    throw std::length_error("layer tween group exceeds tick sample budget");
                samples.push_back({track.target, request.property, value, normalized, true,
                    track.completion, bool(track.completion) && request.completion_bypass});
            }
            // Queue Execute tail-dispatches the next child with this same now.
            // Its first sample supersedes the old endpoint for this property;
            // its own lazy clock anchors here, never at an elapsed old deadline.
            const auto& next = (*track.sequence)[++track.segment_index];
            request = next.request;
            track.display_from = next.display_from;
            track.display_to = next.display_to;
            if (track.group) {
                track.target = next.target;
                track.completion = next.completion;
            }
            track.start = track.end = 0;
            continue;
        }
        if (samples.size() >= limit)
            throw std::length_error("layer timeline exceeds tick sample budget");
        samples.push_back({track.target, request.property, value, normalized, completed,
            completed ? track.completion : std::shared_ptr<const ScriptTag>{},
            completed && track.completion && request.completion_bypass});
        track.finished = completed;
        break;
    }
}

void LayerTimeline::Impl::finish_group(Track& track, std::vector<LayerTweenSample>& samples, std::size_t limit) {
    track.registration_phase = LayerTweenRegistrationPhase::active;
    for (;;) {
        if (samples.size() >= limit) throw std::length_error("Queue Finish exceeds sample budget");
        const auto& request = track.request;
        const bool from = request.yoyo > 0 && (request.yoyo & 1);
        samples.push_back({track.target, request.property, from ? request.from : request.to,
            from ? track.display_from : track.display_to, true, track.completion,
            bool(track.completion) && request.completion_bypass});
        if (track.completion) {
            if (track.authority == UINT64_MAX) throw std::overflow_error("Queue authority exhausted");
            ++track.authority;
            track.paused = true;
            track.finishing = true;
            return;
        }
        if (++track.segment_index == track.sequence->size()) { track.finished = true; return; }
        const auto& child = (*track.sequence)[track.segment_index];
        track.target = child.target; track.request = child.request; track.completion = child.completion;
        track.display_from = child.display_from; track.display_to = child.display_to;
        track.start = track.end = 0;
    }
}

LayerTweenContinuation LayerTimeline::continuation(std::uint64_t queue, std::uint64_t authority) const {
    LayerTweenContinuation token;
    token.owner_ = impl_->continuation_owner; token.queue_id_ = queue; token.authority_ = authority;
    return token;
}
bool LayerTimeline::can_continue(const LayerTweenContinuation& token) const noexcept {
    if (std::this_thread::get_id() != impl_->thread || impl_->reserved
        || token.owner_.lock() != impl_->continuation_owner) return false;
    return std::any_of(impl_->tracks.begin(), impl_->tracks.end(), [&](const auto& track) {
        return track.group && track.paused && track.queue_id == token.queue_id_ && track.authority == token.authority_;
    });
}
LayerTimelineUpdate LayerTimeline::stage_continue(const LayerTweenContinuation& token) {
    require_idle();
    if (!can_continue(token)) throw std::invalid_argument("stale or foreign Queue continuation");
    auto data = std::make_unique<LayerTimelineUpdate::Data>();
    data->tracks = impl_->tracks;
    auto found = std::find_if(data->tracks.begin(), data->tracks.end(), [&](const auto& track) {
        return track.queue_id == token.queue_id_;
    });
    auto& track = *found;
    if (track.authority == UINT64_MAX) throw std::overflow_error("Queue authority exhausted");
    ++track.authority;
    track.paused = false;
    if (++track.segment_index == track.sequence->size()) track.finished = true;
    else {
        const auto& child = (*track.sequence)[track.segment_index];
        track.target = child.target; track.request = child.request; track.completion = child.completion;
        track.display_from = child.display_from; track.display_to = child.display_to;
        track.start = track.end = 0;
        if (track.finishing) Impl::finish_group(track, data->samples, impl_->limits.max_samples);
        else Impl::advance(track, track.pause_time, data->samples, impl_->limits.max_samples);
        if (track.paused) data->samples.back().continuation = continuation(track.queue_id, track.authority);
    }
    data->tracks.erase(std::remove_if(data->tracks.begin(), data->tracks.end(), [](const auto& value) {
        return value.finished;
    }), data->tracks.end());
    if (!data->tracks.empty()) data->clock = impl_->clock;
    return reserve(std::move(data));
}

LayerTimelineUpdate LayerTimeline::stage_advance(std::uint32_t now) {
    require_idle();
    if (impl_->clock && now < *impl_->clock)
        throw std::invalid_argument("layer timeline clock decreased or wrapped");
    if (impl_->tracks.size() > impl_->limits.max_samples)
        throw std::length_error("layer timeline tick exceeds sample budget");
    auto data = std::make_unique<LayerTimelineUpdate::Data>();
    data->tracks = impl_->tracks;
    data->samples.reserve(data->tracks.size());
    for (auto& track : data->tracks) {
        if (track.paused) continue;
        Impl::advance(track, now, data->samples, impl_->limits.max_samples);
        if (track.paused) data->samples.back().continuation = continuation(track.queue_id, track.authority);
    }
    data->tracks.erase(std::remove_if(data->tracks.begin(), data->tracks.end(), [](const auto& track) {
        return track.finished;
    }), data->tracks.end());
    if (!data->tracks.empty()) data->clock = now;
    return reserve(std::move(data));
}

LayerTimelineUpdate LayerTimeline::stage_finish(SceneNodeId target) {
    require_idle();
    if (target == scene_root) throw std::invalid_argument("layer tween finish requires an actual target identity");
    const auto reported = impl_->reports->find(target);
    const auto matches = [&](const auto& track) {
        return track.queue_id ? reported != impl_->reports->end()
            && reported->second.count(static_cast<std::uint32_t>(track.queue_id)) != 0
            : track.target == target;
    };
    auto data = std::make_unique<LayerTimelineUpdate::Data>();
    data->tracks = impl_->tracks;
    if (reported != impl_->reports->end()) {
        auto reports = std::make_shared<Impl::Reports>(*impl_->reports);
        reports->erase(target); data->reports = std::move(reports);
    }
    for (auto& track : data->tracks) {
        if (!matches(track)) continue;
        if (track.group) {
            if (track.authority == UINT64_MAX) throw std::overflow_error("Queue authority exhausted");
            ++track.authority;
            // The paused endpoint/action was already published. Finish during
            // that callback consumes it without repeating either effect.
            if (track.paused) {
                track.paused = false;
                if (++track.segment_index == track.sequence->size()) { track.finished = true; continue; }
                const auto& child = (*track.sequence)[track.segment_index];
                track.target = child.target; track.request = child.request; track.completion = child.completion;
                track.display_from = child.display_from; track.display_to = child.display_to;
                track.start = track.end = 0;
            }
            Impl::finish_group(track, data->samples, impl_->limits.max_samples);
            if (track.paused) data->samples.back().continuation = continuation(track.queue_id, track.authority);
        } else {
            if (data->samples.size() >= impl_->limits.max_samples)
                throw std::length_error("layer tween Finish exceeds sample budget");
            const bool future_last = track.sequence && track.segment_index + 1 < track.sequence->size();
            const auto& request = future_last ? track.sequence->back().request : track.request;
            const float from = future_last ? track.sequence->back().display_from : track.display_from;
            const float to = future_last ? track.sequence->back().display_to : track.display_to;
            const bool reverse = request.yoyo > 0 && (request.yoyo & 1);
            data->samples.push_back({track.target, request.property, reverse ? request.from : request.to,
                reverse ? from : to, true, track.completion, bool(track.completion) && request.completion_bypass});
            track.finished = true;
        }
    }
    data->tracks.erase(std::remove_if(data->tracks.begin(), data->tracks.end(), [](const auto& track) {
        return track.finished;
    }), data->tracks.end());
    if (!data->tracks.empty()) data->clock = impl_->clock;
    return reserve(std::move(data));
}

LayerTimelineUpdate LayerTimeline::stage_cancel(SceneNodeId target) {
    require_idle();
    return stage_cancel(std::vector<SceneNodeId>{target});
}
LayerTimelineUpdate LayerTimeline::stage_cancel(const std::vector<SceneNodeId>& targets) {
    return stage_cancel_impl(targets, false);
}
LayerTimelineUpdate LayerTimeline::stage_retire_targets(const std::vector<SceneNodeId>& targets) {
    return stage_cancel_impl(targets, true);
}
LayerTimelineUpdate LayerTimeline::stage_cancel_impl(const std::vector<SceneNodeId>& targets, bool retired) {
    require_idle();
    if (targets.size() > maximum_tracks) throw std::length_error("layer timeline retirement batch exceeds bounds");
    if (std::find(targets.begin(), targets.end(), scene_root) != targets.end())
        throw std::invalid_argument("layer timeline retirement requires actual identities");
    auto data = std::make_unique<LayerTimelineUpdate::Data>();
    data->tracks = impl_->tracks;
    data->tracks.erase(std::remove_if(data->tracks.begin(), data->tracks.end(), [&](const auto& track) {
        const auto selected = [&](SceneNodeId id) { return std::find(targets.begin(), targets.end(), id) != targets.end(); };
        if (!track.queue_id || retired) {
            if (selected(track.target)) return true;
            if (!track.queue_id) return false;
        }
        if (retired && track.group && std::any_of(track.sequence->begin(), track.sequence->end(),
                [&](const auto& child) { return selected(child.target); })) return true;
        for (const auto target : targets) {
            const auto report = impl_->reports->find(target);
            if (report != impl_->reports->end()
                && report->second.count(static_cast<std::uint32_t>(track.queue_id))) return true;
        }
        return false;
    }), data->tracks.end());
    if (std::any_of(targets.begin(), targets.end(), [&](auto id) { return impl_->reports->count(id); })) {
        auto reports = std::make_shared<Impl::Reports>(*impl_->reports);
        for (const auto id : targets) reports->erase(id);
        data->reports = std::move(reports);
    }
    if (!data->tracks.empty()) data->clock = impl_->clock;
    return reserve(std::move(data));
}
std::optional<LayerTweenRegistration> LayerTimeline::query_registration(std::uint64_t id) const {
    require_thread();
    if (!id || id > UINT32_MAX) return std::nullopt;
    for (const auto phase : {LayerTweenRegistrationPhase::active, LayerTweenRegistrationPhase::reserved})
        for (const auto& track : impl_->tracks)
            if (track.queue_id && !track.finished && track.queue_id == id && track.registration_phase == phase)
                return LayerTweenRegistration{track.queue_id, track.target, track.request.property,
                    track.registration_phase, track.paused, track.finishing, track.pause_time,
                    track.segment_index, track.sequence ? track.sequence->size() : 1, track.group};
    return std::nullopt;
}
std::vector<std::uint64_t> LayerTimeline::registration_ids(SceneNodeId target) const {
    require_thread();
    std::vector<std::uint64_t> ids;
    if (target == scene_root) return ids;
    const auto report = impl_->reports->find(target);
    if (report != impl_->reports->end())
        for (const auto id : report->second) if (query_registration(id)) ids.push_back(id);
    return ids;
}
std::vector<std::uint64_t> LayerTimeline::reported_registration_ids(SceneNodeId owner) const {
    require_thread();
    const auto found = impl_->reports->find(owner);
    if (found == impl_->reports->end()) return {};
    return {found->second.begin(), found->second.end()};
}
std::vector<SceneNodeId> LayerTimeline::reported_owners() const {
    require_thread();
    std::vector<SceneNodeId> owners;
    owners.reserve(impl_->reports->size());
    for (const auto& report : *impl_->reports) owners.push_back(report.first);
    return owners;
}
std::size_t LayerTimeline::reported_registration_metadata_bytes() const {
    require_thread();
    return Impl::report_storage_bytes(*impl_->reports);
}
std::size_t LayerTimeline::registration_copy_preparation_bytes(SceneNodeId source, SceneNodeId destination) const {
    require_idle();
    if (!source || !destination)
        throw std::invalid_argument("layer Queue report copy requires actual receiver identities");
    std::size_t bytes = sizeof(LayerTimelineUpdate::Data);
    Impl::add_report_bytes(bytes, impl_->tracks.size(), sizeof(Impl::Track));
    if (source == destination) return bytes; // Reports remain the same shared owner.
    const auto from = impl_->reports->find(source), to = impl_->reports->find(destination);
    const auto from_count = from == impl_->reports->end() ? 0 : from->second.size();
    const auto to_count = to == impl_->reports->end() ? 0 : to->second.size();
    const auto owners = impl_->reports->size() - std::size_t(to_count != 0)
        + std::size_t(from_count != 0);
    const auto retained = Impl::report_memberships(*impl_->reports) - to_count;
    if (owners > maximum_registration_owners
        || from_count > maximum_registration_memberships - retained)
        throw std::length_error("layer Queue copied report budget exceeded");
    // The old immutable catalog remains live. This is only the EXTRA candidate
    // copy plus a conservative replacement-set peak before old nodes are freed.
    // Track payloads/segments are immutable shared owners, not deep copies.
    Impl::add_report_bytes(bytes, Impl::report_storage_bytes(*impl_->reports));
    Impl::add_report_bytes(bytes, from_count, Impl::report_node_bytes(sizeof(std::uint32_t)));
    if (from_count && !to_count)
        Impl::add_report_bytes(bytes, 1, Impl::report_node_bytes(sizeof(Impl::Reports::value_type)));
    return bytes;
}
LayerTimelineUpdate LayerTimeline::stage_copy_registrations(SceneNodeId source, SceneNodeId destination) {
    (void)registration_copy_preparation_bytes(source, destination);
    auto data = std::make_unique<LayerTimelineUpdate::Data>();
    data->tracks = impl_->tracks; data->clock = impl_->clock;
    if (source != destination) {
        const auto from = impl_->reports->find(source);
        auto reports = std::make_shared<Impl::Reports>(*impl_->reports);
        if (from == impl_->reports->end()) reports->erase(destination);
        else (*reports)[destination] = from->second;
        Impl::validate_reports(*reports); data->reports = std::move(reports);
    }
    return reserve(std::move(data));
}
LayerTimelineUpdate LayerTimeline::stage_cancel_registration(std::uint64_t id) {
    require_idle();
    if (!query_registration(id)) return {};
    auto data = std::make_unique<LayerTimelineUpdate::Data>();
    data->tracks = impl_->tracks;
    data->tracks.erase(std::remove_if(data->tracks.begin(), data->tracks.end(), [&](const auto& track) {
        return track.queue_id == id;
    }), data->tracks.end());
    if (!data->tracks.empty()) data->clock = impl_->clock;
    return reserve(std::move(data));
}
void LayerTimeline::prepare_registration_adoption(const LayerTimeline& live) {
    require_idle(); live.require_idle();
    if (!impl_->tracks.empty() || impl_->clock || !impl_->reports->empty())
        throw std::logic_error("layer Queue registration adoption requires an empty candidate");
    impl_->next_queue_id = std::max(impl_->next_queue_id, live.impl_->next_queue_id);
}
LayerTimelineUpdate LayerTimeline::stage_clear() {
    require_idle();
    return reserve(std::make_unique<LayerTimelineUpdate::Data>());
}

bool LayerTimeline::can_commit(const LayerTimelineUpdate& update) const noexcept {
    return std::this_thread::get_id() == impl_->thread && update.data_
        && update.data_->owner == impl_ && update.data_->owns_reservation && impl_->reserved;
}
bool LayerTimeline::commit(LayerTimelineUpdate&& update) noexcept {
    if (!can_commit(update)) return false;
    impl_->tracks.swap(update.data_->tracks);
    impl_->clock = update.data_->clock;
    impl_->next_queue_id = *update.data_->next_queue_id;
    impl_->reports.swap(update.data_->reports);
    impl_->reserved = false;
    update.data_->owns_reservation = false;
    update.data_.reset();
    return true;
}
std::size_t LayerTimeline::metadata_bytes() const {
    require_idle();
    std::size_t bytes = sizeof(Impl);
    const auto add = [&](std::size_t count) {
        if (count > std::numeric_limits<std::size_t>::max() - bytes)
            throw std::length_error("layer timeline metadata extent overflow");
        bytes += count;
    };
    const auto vector_bytes = [&](std::size_t capacity, std::size_t width) {
        if (capacity > std::numeric_limits<std::size_t>::max() / width)
            throw std::length_error("layer timeline metadata capacity overflow");
        add(capacity * width);
    };
    // Legacy owner capacities exclude allocator/control-block bookkeeping.
    // The wrapper report catalog additionally declares tree/control allowances.
    // Requests stored inline in Track/Segment have no extra object charge.
    const auto tag_payload = [&](const ScriptTag& tag) {
        add(tag.name.capacity()); add(1);
        add(tag.source.capacity()); add(1);
        vector_bytes(tag.parameters.size(), sizeof(decltype(tag.parameters)::value_type));
        for (const auto& field : tag.parameters) {
            add(field.first.capacity()); add(1);
            add(field.second.capacity()); add(1);
        }
    };
    const auto owned_tag = [&](const std::shared_ptr<const ScriptTag>& tag) {
        if (tag) { add(sizeof(ScriptTag)); tag_payload(*tag); }
    };
    vector_bytes(impl_->tracks.capacity(), sizeof(Impl::Track));
    add(sizeof(unsigned char)); // The actual continuation authority owner.
    add(Impl::report_storage_bytes(*impl_->reports));
    for (const auto& track : impl_->tracks) {
        if (track.request.completion) tag_payload(*track.request.completion);
        if (!track.sequence) { owned_tag(track.completion); continue; }
        add(sizeof(std::vector<Impl::Segment>));
        vector_bytes(track.sequence->capacity(), sizeof(Impl::Segment));
        for (const auto& child : *track.sequence) {
            if (child.request.completion) tag_payload(*child.request.completion);
            owned_tag(child.completion);
        }
        // A sequence Track::completion is the current Segment's same immutable
        // tag owner, already charged above; it is not a second copy.
    }
    return bytes;
}
std::size_t LayerTimeline::size() const { require_thread(); return impl_->tracks.size(); }
std::optional<std::uint32_t> LayerTimeline::clock() const { require_thread(); return impl_->clock; }
bool LayerTimeline::has_staged_update() const { require_thread(); return impl_->reserved; }
} // namespace selenis
