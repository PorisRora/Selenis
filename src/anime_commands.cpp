// SPDX-License-Identifier: GPL-3.0-or-later
#include "decimal_chars.hpp"
#include "selenis/command_policy.hpp"
#include "selenis/anime_commands.hpp"
#include "selenis/layer_tree.hpp"
#include "selenis/layer_group_owner.hpp"
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace selenis {
namespace {
constexpr std::size_t max_file_bytes = 1024;
std::atomic<std::uint64_t> animation_metadata_revision{0};
std::atomic<std::uint64_t> animation_metadata_growth{0};

void record_animation_metadata_growth(std::size_t bytes) noexcept {
    constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
    auto growth = animation_metadata_growth.load(std::memory_order_relaxed);
    while (growth != maximum) {
        const auto next = bytes > maximum - growth ? maximum : growth + bytes;
        if (animation_metadata_growth.compare_exchange_weak(growth, next, std::memory_order_relaxed)) break;
    }
    auto revision = animation_metadata_revision.load(std::memory_order_relaxed);
    while (revision != std::numeric_limits<std::uint64_t>::max()
        && !animation_metadata_revision.compare_exchange_weak(
            revision, revision + 1, std::memory_order_relaxed)) {}
}

const std::string& required(const ScriptTag& tag, const char* key) {
    const auto field = tag.parameters.find(key);
    if (field == tag.parameters.end())
        throw std::invalid_argument(std::string("anime requires ") + key);
    return field->second;
}

std::int32_t integer(std::string_view text) {
    if (!text.empty() && text.front() == '+') text.remove_prefix(1);
    if (text.empty()) throw std::invalid_argument("anime requires decimal int32 bytes");
    std::int32_t value = 0;
    const auto result = parse_decimal_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size())
        throw std::invalid_argument("anime requires decimal int32 bytes");
    return value;
}

std::uint32_t time_value(std::string_view text) {
    const auto result = integer(text);
    if (result < 0) throw std::invalid_argument("anime time must be nonnegative int32 milliseconds");
    return static_cast<std::uint32_t>(result);
}

double alpha(std::string_view text) {
    if (!text.empty() && text.front() == '+') text.remove_prefix(1);
    double value = 0;
    const auto result = parse_decimal_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size()
        || !std::isfinite(value) || value < 0 || value > 255)
        throw std::invalid_argument("anime alpha must be a finite decimal within 0..255");
    return static_cast<float>(value) / 255.f;
}

Color tint(std::string_view text) {
    if (text.size() != 6) throw std::invalid_argument("anime colormultiply requires six hex digits");
    std::uint32_t value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value, 16);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size()
        || text.front() == '-' || text.front() == '+')
        throw std::invalid_argument("anime colormultiply requires six hex digits");
    return {double((value >> 16) & 255) / 255, double((value >> 8) & 255) / 255,
            double(value & 255) / 255, 1};
}

PixelRect clip(std::string_view text) {
    int parts[4]{};
    for (unsigned i = 0; i < 4; ++i) {
        const auto comma = text.find(',');
        if ((i < 3 && comma == text.npos) || (i == 3 && comma != text.npos))
            throw std::invalid_argument("anime clip requires x,y,width,height");
        const auto part = text.substr(0, comma);
        auto digits = part;
        if (!digits.empty() && (digits.front() == '-' || digits.front() == '+')) digits.remove_prefix(1);
        if (digits.empty() || !std::all_of(digits.begin(), digits.end(), [](char c) {
            return c >= '0' && c <= '9';
        })) throw std::invalid_argument("anime clip requires signed integral components");
        parts[i] = integer(part);
        if (comma != text.npos) text.remove_prefix(comma + 1);
    }
    return {parts[0], parts[1], parts[2], parts[3]};
}

void validate_frame(const AnimeFrame& frame) {
    if (frame.owner) {
        const auto property=frame.owner->property(false);
        if (!property.valid()) throw std::invalid_argument("anime frame requires its actual live property owner");
        validate_scene_node(property.snapshot().node);
        return;
    }
    if (frame.file.empty() || frame.file.size() > max_file_bytes
        || std::any_of(frame.file.begin(), frame.file.end(), [](char c) {
            return static_cast<unsigned char>(c) < 32 || c == 127;
        })) throw std::invalid_argument("anime file requires bounded nonempty resource bytes");
    if (!std::isfinite(frame.opacity) || frame.opacity < 0 || frame.opacity > 1)
        throw std::invalid_argument("anime opacity must be within 0..1");
    validate_color(frame.tint);
    (void)compose_layer_transform(frame.transform);
}

void validate_request(const AnimeRequest& request) {
    (void)LayerPath::parse(request.layer);
    if (request.time_ms > std::uint32_t(INT32_MAX) || request.repeat < -1)
        throw std::invalid_argument("anime time/repeat outside supported int32 domain");
    if (request.mode == AnimeMode::init) {
        if (request.time_ms != 0)
            throw std::invalid_argument("anime init time is outside supported domain");
    } else if (request.mode == AnimeMode::add || request.mode == AnimeMode::end) {
        if (request.repeat != -1)
            throw std::invalid_argument("anime loop is supported only on init");
    } else throw std::invalid_argument("unsupported anime mode");
    if (request.mode == AnimeMode::end) {
        if (request.frame) throw std::invalid_argument("anime end must not have image properties");
    } else {
        if (!request.frame) throw std::invalid_argument("anime init/add requires a real frame specification");
        validate_frame(*request.frame);
    }
}
} // namespace

AnimeRequest prepare_anime_request(const ScriptTag& tag) {
    (void)validate_tag(tag);
    if (tag.name != "anime") throw std::invalid_argument("anime requires exact anime command");
    for (const auto& field : tag.parameters)
        if (field.second.find('\0') != std::string::npos)
            throw std::invalid_argument("NUL in anime fields is unsupported");
    AnimeRequest request;
    request.layer = required(tag, "id");
    const auto& mode = required(tag, "mode");
    if (mode == "init") request.mode = AnimeMode::init;
    else if (mode == "add") request.mode = AnimeMode::add;
    else if (mode == "end") request.mode = AnimeMode::end;
    else throw std::invalid_argument("unsupported anime mode: " + mode);

    AnimeFrame frame;
    if (request.mode != AnimeMode::end) frame.file = required(tag, "file");
    for (const auto& field : tag.parameters) {
        const auto& key = field.first;
        const auto& value = field.second;
        if (key == "id" || key == "mode") continue;
        if (key == "loop" && request.mode == AnimeMode::init) {
            request.repeat = integer(value);
        } else if (key == "time" && request.mode != AnimeMode::init) {
            request.time_ms = time_value(value);
        } else if (request.mode != AnimeMode::end && key == "file") {
            continue;
        } else if (request.mode != AnimeMode::end && key == "layermode") {
            // AnimeFrame materializes an ordinary RGBA image SceneNode. An
            // explicit normal request selects that same real drawing path.
            if (value != "normal" && !command_log_and_return)
                throw std::invalid_argument("anime layermode supports exact normal only");
        } else if (request.mode != AnimeMode::end && key == "clip") {
            frame.source = clip(value);
        } else if (request.mode != AnimeMode::end && layer_transform_field(key)) {
            if (key == "anchorx") frame.center_anchor_x = false;
            if (key == "anchory") frame.center_anchor_y = false;
        } else if (request.mode != AnimeMode::end && key == "alpha") {
            frame.opacity = alpha(value);
        } else if (request.mode != AnimeMode::end && key == "visible") {
            if (value != "0" && value != "1")
                throw std::invalid_argument("anime visible supports exact 0/1");
            frame.visible = value == "1";
        } else if (request.mode != AnimeMode::end && key == "colormultiply") {
            frame.tint = tint(value);
        } else { if (!command_log_and_return) throw std::invalid_argument("unsupported anime field: " + key); }
    }
    if (request.mode != AnimeMode::end) {
        frame.transform = prepare_layer_transform(tag, {});
        request.frame = std::make_shared<const AnimeFrame>(std::move(frame));
    }
    validate_request(request);
    return request;
}

LayerAnimationRequest prepare_layer_animation_request(const ScriptTag& tag) {
    (void)validate_tag(tag);
    if (tag.name != "anime") throw std::invalid_argument("anime requires exact anime command");
    for (const auto& field : tag.parameters)
        if (field.second.find('\0') != std::string::npos)
            throw std::invalid_argument("NUL in anime fields is unsupported");
    LayerAnimationRequest request;
    request.layer = required(tag, "id");
    (void)LayerPath::parse(request.layer);
    const auto& mode = required(tag, "mode");
    if (mode == "init") request.mode = AnimeMode::init;
    else if (mode == "add") request.mode = AnimeMode::add;
    else if (mode == "end") request.mode = AnimeMode::end;
    else throw std::invalid_argument("unsupported anime mode: " + mode);
    if (const auto loop = tag.parameters.find("loop"); loop != tag.parameters.end()
        && (!command_log_and_return || request.mode == AnimeMode::init)) {
        if (request.mode != AnimeMode::init)
            throw std::invalid_argument("anime loop is supported only on init");
        request.repeat = integer(loop->second);
    }
    if (const auto time = tag.parameters.find("time"); time != tag.parameters.end()
        && (!command_log_and_return || request.mode != AnimeMode::init)) {
        if (request.mode == AnimeMode::init)
            throw std::invalid_argument("anime init does not accept a frame time");
        request.time_ms = static_cast<std::uint32_t>(integer(time->second));
    }
    if (request.mode == AnimeMode::end) {
        for (const auto& field : tag.parameters)
            if (field.first != "id" && field.first != "mode" && field.first != "time"
                && !event_routing_field(tag, field.first))
                { if (!command_log_and_return) throw std::invalid_argument("anime end has no frame property consumer"); }
    } else {
        auto properties = tag;
        for (const auto* control : {"id", "mode", "time", "loop"}) properties.parameters.erase(control);
        request.frame_properties = std::move(properties);
    }
    return request;
}

SceneNode make_anime_frame_node(const AnimeFrame& frame, std::shared_ptr<const RgbaImage> image) {
    validate_frame(frame);
    if (frame.owner) return frame.owner->property(false).snapshot().node;
    const ImageLimits limits;
    if (!image || !image->width || !image->height || image->width > limits.max_dimension
        || image->height > limits.max_dimension
        || std::uint64_t(image->width) * image->height * 4 > limits.max_rgba_bytes
        || std::uint64_t(image->width) * image->height * 4 != image->pixels.size())
        throw std::invalid_argument("anime frame requires valid bounded real RGBA image ownership");
    std::optional<PixelRect> source;
    if (frame.source && frame.source->width > 0 && frame.source->height > 0) {
        source = intersect_pixels(*frame.source, {0, 0, int(image->width), int(image->height)});
        // A disjoint intersection may retain an off-image origin; publish a
        // canonical empty crop so every renderer can validate the owned image.
        if (!source->width || !source->height) source = PixelRect{0, 0, 0, 0};
    }
    auto transform = frame.transform;
    if (frame.center_anchor_x) transform.anchor.x = float(image->width) * .5f;
    if (frame.center_anchor_y) transform.anchor.y = float(image->height) * .5f;
    SceneNode result;
    result.kind = SceneNodeKind::image;
    result.bounds = {0, 0, double(source ? source->width : image->width),
                          double(source ? source->height : image->height)};
    result.properties.transform = compose_layer_transform(transform);
    result.properties.transform_active = layer_transform_active(transform);
    result.properties.opacity = frame.opacity;
    result.properties.visible = frame.visible;
    result.properties.tint = frame.tint;
    result.image = std::move(image);
    result.source = source;
    return result;
}

AnimeCommands::AnimeCommands(AnimeLimits limits) : limits_(limits) {
    if (limits.max_animations > 4096 || limits.max_frames > 65536
        || limits.max_metadata_bytes > 64 * 1024 * 1024)
        throw std::invalid_argument("anime limits exceed absolute project bounds");
}

AnimeCommands& AnimeCommands::operator=(const AnimeCommands& other) {
    if (this != &other) {
        AnimeCommands staged(other);
        swap(staged);
    }
    return *this;
}

void AnimeCommands::swap(AnimeCommands& other) noexcept {
    std::swap(limits_, other.limits_);
    tracks_.swap(other.tracks_);
    clock_.swap(other.clock_);
}

std::size_t AnimeCommands::frame_count() const noexcept {
    std::size_t count = 0;
    for (const auto& track : tracks_) count += track.second.frames.size();
    return count;
}

std::size_t AnimeCommands::metadata_bytes() const noexcept {
    std::size_t bytes = 0;
    for (const auto& track : tracks_) {
        bytes += sizeof(Track) + track.second.layer.size();
        for (const auto& frame : track.second.frames) {
            bytes += sizeof(frame);
            if (frame.second) bytes += sizeof(AnimeFrame) + frame.second->file.size();
        }
    }
    return bytes;
}

void AnimeCommands::check_limits() const {
    if (size() > limits_.max_animations || frame_count() > limits_.max_frames
        || metadata_bytes() > limits_.max_metadata_bytes)
        throw std::length_error("anime count/frame/metadata budget exceeded");
}

void AnimeCommands::apply(SceneNodeId target, const AnimeRequest& request) {
    if (target == scene_root) throw std::invalid_argument("anime requires a real stable target ID");
    validate_request(request);
    AnimeCommands staged(*this);
    staged.apply_in_place(target, request);
    staged.check_limits();
    swap(staged);
}

void AnimeCommands::apply_in_place(SceneNodeId target, const AnimeRequest& request) {
    if (request.mode == AnimeMode::init) {
        Track track;
        track.layer = request.layer;
        track.remaining_repeat = request.repeat;
        // Deep copy C++ ingress too: a caller may retain a mutable shared alias.
        track.frames.emplace(0, std::make_shared<const AnimeFrame>(*request.frame));
        tracks_.insert_or_assign(target, std::move(track));
        return;
    }
    const auto found = tracks_.find(target);
    if (found == tracks_.end() || found->second.layer != request.layer)
        throw std::invalid_argument("anime add/end requires the initialized captured identity");
    if (request.time_ms == 0) return;
    auto& track = found->second;
    const auto last = std::prev(track.frames.end());
    const bool ended = !last->second;
    if (request.mode == AnimeMode::add) {
        if (ended && request.time_ms > last->first)
            throw std::invalid_argument("anime frame beyond an existing terminal marker is unsupported");
        track.frames.insert_or_assign(request.time_ms,
                                      std::make_shared<const AnimeFrame>(*request.frame));
    } else {
        if (request.time_ms < last->first || (ended && request.time_ms != last->first))
            throw std::invalid_argument("anime end requires a sole terminal entry");
        if (request.time_ms == track.frame_time_ms)
            throw std::invalid_argument("anime end overwriting the already selected live frame is unsupported");
        track.frames.insert_or_assign(request.time_ms, nullptr);
    }
    track.completed = false;
}

std::optional<AnimeSample> AnimeCommands::sample(SceneNodeId target) const {
    const auto found = tracks_.find(target);
    if (found == tracks_.end()) return std::nullopt;
    const auto& track = found->second;
    const auto frame = track.frames.find(track.frame_time_ms);
    if (frame == track.frames.end() || !frame->second)
        throw std::logic_error("anime selected frame ownership invariant failed");
    const auto next = std::next(frame);
    return AnimeSample{target, frame->second, frame->first, track.cycle, track.completed,
                       next != track.frames.end() && bool(next->second)};
}

std::shared_ptr<const AnimeFrame> AnimeCommands::initial_frame(SceneNodeId target) const noexcept {
    const auto track = tracks_.find(target);
    if (track == tracks_.end()) return {};
    const auto frame = track->second.frames.find(0);
    return frame == track->second.frames.end() ? nullptr : frame->second;
}

std::vector<AnimeSample> AnimeCommands::advance(std::uint32_t now_ms) {
    std::vector<SceneNodeId> evaluated;
    evaluated.reserve(tracks_.size());
    for (const auto& track : tracks_) evaluated.push_back(track.first);
    return advance(now_ms, evaluated);
}

std::vector<AnimeSample> AnimeCommands::advance(std::uint32_t now_ms,
                                               const std::vector<SceneNodeId>& evaluated) {
    if (clock_ && now_ms < *clock_)
        throw std::invalid_argument("anime clock reversal/wrap is unsupported; reset at lifecycle boundary");
    auto identities = evaluated;
    std::sort(identities.begin(), identities.end());
    if (std::adjacent_find(identities.begin(), identities.end()) != identities.end())
        throw std::invalid_argument("anime evaluated IDs must be unique");
    for (auto id : identities)
        if (!contains(id)) throw std::invalid_argument("anime evaluated ID must be an owned real target");
    AnimeCommands staged(*this);
    std::vector<AnimeSample> result;
    result.reserve(identities.size());
    for (auto id : identities) {
        auto& track = staged.tracks_.at(id);
        if (!track.completed) {
            if (track.start_ms == 0) track.start_ms = now_ms;
            std::uint32_t elapsed = now_ms - track.start_ms;
            const auto last = std::prev(track.frames.end());
            if (!last->second && elapsed >= last->first) {
                const auto duration = last->first; // Nonzero by Add's zero guard.
                const std::uint32_t passed = elapsed / duration;
                const std::uint32_t repeats = track.remaining_repeat < 0 ? passed
                    : std::min(passed, static_cast<std::uint32_t>(track.remaining_repeat));
                track.start_ms += repeats * duration; // Product <= elapsed, cannot wrap.
                track.cycle += repeats;
                if (track.remaining_repeat >= 0)
                    track.remaining_repeat -= static_cast<std::int32_t>(repeats);
                elapsed -= repeats * duration;
                if (elapsed >= duration) {
                    track.completed = true;
                    elapsed = duration - 1;
                }
                track.frame_time_ms = 0;
            }
            auto frame = track.frames.upper_bound(elapsed);
            --frame; // Init always owns key zero; terminal has been excluded.
            track.frame_time_ms = frame->first;
        }
        result.push_back(*staged.sample(id));
    }
    if (staged.empty()) staged.clock_.reset();
    else staged.clock_ = now_ms;
    swap(staged);
    return result;
}

void AnimeCommands::erase(SceneNodeId target) noexcept {
    tracks_.erase(target);
    if (empty()) clock_.reset();
}

void AnimeCommands::erase(const std::vector<SceneNodeId>& targets) noexcept {
    for (auto target : targets) erase(target);
}

void AnimeCommands::clear() noexcept {
    tracks_.clear();
    clock_.reset();
}

namespace {
std::size_t animation_add(std::size_t a,std::size_t b) {
    if (b>std::numeric_limits<std::size_t>::max()-a) throw std::length_error("animation metadata overflow");
    return a+b;
}
std::size_t animation_bytes(const LayerAnimationValue& value) {
    std::size_t bytes=sizeof(LayerAnimationValue);
    for (const auto& frame:value.frames) {
        bytes=animation_add(bytes,sizeof(frame)+4*sizeof(void*));
        if (frame.second) bytes=animation_add(bytes,sizeof(AnimeFrame)+frame.second->file.capacity());
        // The actual ordinary child has fixed-size bank/input configuration in
        // addition to its separately charged property cell. Repeated aliases
        // are conservatively charged per table entry, like AnimeFrame metadata.
        if (frame.second && std::dynamic_pointer_cast<LayerPropertyChild>(frame.second->owner))
            bytes=animation_add(bytes,sizeof(LayerPropertyChild));
    }
    // Shared frame-object/callback/source ownership is charged by G/U/R owners.
    // This is declared frame-table metadata, not a physical allocator RSS cap.
    return bytes;
}
void animation_validate(const LayerAnimationValue& value,const AnimeLimits& limits,const LayerAnimationState* receiver) {
    if (value.frames.size()>limits.max_frames) throw std::length_error("animation retained frame budget exceeded");
    for (const auto& frame:value.frames) if (frame.second) validate_frame(*frame.second);
    if (const auto zero=value.frames.find(0);zero!=value.frames.end()&&!zero->second)
        throw std::invalid_argument("null key-zero animation frame is outside the supported safe domain");
    std::vector<std::shared_ptr<LayerAnimationState>> states;
    const auto enqueue=[&](const std::shared_ptr<const AnimeFrame>& frame) {
        if (!frame||!frame->owner) return;
        if (auto state=frame->owner->property(false).animation_state()) {
            if (state.get()==receiver) throw std::logic_error("cyclic Animation frame ownership is unsupported");
            if (states.size()==4096) throw std::length_error("Animation frame ownership traversal exceeds its project budget");
            if (std::find(states.begin(),states.end(),state)==states.end()) states.push_back(std::move(state));
        }
    };
    for (const auto& frame:value.frames) enqueue(frame.second);
    for (std::size_t index=0;index<states.size();++index)
        for (const auto& frame:states[index]->read()->frames) enqueue(frame.second);
}
void calculate_frame(LayerAnimationValue& value,std::uint32_t now) {
    if (value.last_now && std::uint32_t(now-*value.last_now)>std::uint32_t(INT32_MAX))
        throw std::invalid_argument("animation common Now exceeded the bounded forward uint32 window");
    value.last_now=now;
    if (!value.start_ms) value.start_ms=now;
    value.completed=false;
    auto current=value.frames.find(value.frame_time_ms);
    if (current==value.frames.end()) return;
    auto next=std::next(current);
    auto elapsed=std::uint32_t(now-value.start_ms);
    bool restarted=false;
    for (;;) {
        if (restarted) {
            // At key zero, every complete cycle stops at the first null entry.
            // Catch up whole cycles arithmetically at the supplied fixed Now;
            // no per-cycle callbacks/rendering are elided by this leaf.
            auto marker=value.frames.begin();
            while (marker!=value.frames.end()&&marker->second) ++marker;
            if (marker!=value.frames.end()&&marker->first&&value.remaining_repeat) {
                auto cycles=elapsed/marker->first;
                if (value.remaining_repeat>0) cycles=std::min(cycles,std::uint32_t(value.remaining_repeat));
                if (cycles) {
                    if (cycles>std::numeric_limits<std::uint64_t>::max()-value.cycle)
                        throw std::length_error("animation project cycle counter exhausted");
                    value.start_ms+=cycles*marker->first; value.cycle+=cycles; value.dirty|=4;
                    if (value.remaining_repeat>0) value.remaining_repeat-=std::int32_t(cycles);
                    elapsed=std::uint32_t(now-value.start_ms);
                }
            }
            restarted=false;
        }
        if (next==value.frames.end()||next->first>elapsed) return;
        if (next->second) { value.frame_time_ms=next->first; value.dirty|=4; ++next; continue; }
        if (!value.remaining_repeat) { value.completed=true; return; }
        if (!next->first) throw std::logic_error("zero-duration animation marker is unsupported");
        if (value.cycle==std::numeric_limits<std::uint64_t>::max())
            throw std::length_error("animation project cycle counter exhausted");
        if (value.remaining_repeat>0) --value.remaining_repeat;
        value.start_ms+=next->first; value.frame_time_ms=0; value.dirty|=4; ++value.cycle;
        elapsed=std::uint32_t(now-value.start_ms);
        current=value.frames.find(0);
        if (current==value.frames.end()) return;
        next=std::next(current); restarted=true;
    }
}
}
struct LayerAnimationState::Data {
    AnimeLimits limits;
    std::uint64_t revision=1;
    std::size_t reserved=0;
    std::shared_ptr<const LayerAnimationValue> value=std::make_shared<const LayerAnimationValue>();
    std::vector<std::weak_ptr<const LayerAnimationValue>> retained;
    Data() { retained.reserve(8); retained.push_back(value); }
};
struct LayerAnimationEdit::Data {
    std::shared_ptr<LayerAnimationState::Data> owner;
    std::shared_ptr<const LayerAnimationValue> value;
    std::uint64_t revision=0;
    std::size_t charge=0;
    bool committed=false;
    ~Data() { if (owner) owner->reserved-=charge; }
};
LayerAnimationEdit::LayerAnimationEdit()=default;
LayerAnimationEdit::~LayerAnimationEdit()=default;
LayerAnimationEdit::LayerAnimationEdit(LayerAnimationEdit&&) noexcept=default;
LayerAnimationEdit& LayerAnimationEdit::operator=(LayerAnimationEdit&&) noexcept=default;
std::shared_ptr<const LayerAnimationValue> LayerAnimationEdit::candidate() const noexcept { return data_?data_->value:nullptr; }
bool LayerAnimationEdit::committed() const noexcept { return data_&&data_->committed; }
void LayerAnimationEdit::retire() noexcept { data_.reset(); }
LayerAnimationState::LayerAnimationState(AnimeLimits limits):data_(std::make_shared<Data>()) {
    if (!limits.max_frames||limits.max_frames>65536||!limits.max_metadata_bytes
        ||limits.max_metadata_bytes>64*1024*1024) throw std::invalid_argument("animation state requires bounded frame/metadata limits");
    data_->limits=limits;
    if (metadata_bytes()>limits.max_metadata_bytes) throw std::length_error("animation default metadata exceeds its budget");
}
LayerAnimationState::~LayerAnimationState()=default;
std::shared_ptr<const LayerAnimationValue> LayerAnimationState::read() const noexcept { return data_->value; }
std::uint64_t LayerAnimationState::revision() const noexcept { return data_->revision; }
std::uint64_t LayerAnimationState::metadata_growth_revision() noexcept {
    return animation_metadata_revision.load(std::memory_order_relaxed);
}
std::uint64_t LayerAnimationState::cumulative_metadata_growth() noexcept {
    return animation_metadata_growth.load(std::memory_order_relaxed);
}
std::size_t LayerAnimationState::metadata_bytes() const {
    auto bytes=animation_add(sizeof(Data),data_->retained.capacity()*sizeof(data_->retained.front()));
    for (const auto& reference:data_->retained) if (const auto value=reference.lock())
        bytes=animation_add(bytes,animation_bytes(*value));
    return animation_add(bytes,data_->reserved);
}
LayerAnimationValue LayerAnimationState::copy_value() const {
    if (animation_add(metadata_bytes(),animation_bytes(*data_->value))>data_->limits.max_metadata_bytes)
        throw std::length_error("animation value preparation exceeds its peak metadata budget");
    return *data_->value;
}
LayerAnimationEdit LayerAnimationState::prepare(LayerAnimationValue value) {
    animation_validate(value,data_->limits,this);
    if (data_->revision==std::numeric_limits<std::uint64_t>::max()) throw std::length_error("animation revision exhausted");
    auto& retained=data_->retained;
    retained.erase(std::remove_if(retained.begin(),retained.end(),[](const auto& entry) { return entry.expired(); }),retained.end());
    if (retained.size()>=256) throw std::length_error("animation retained value count exceeded");
    const bool grow=retained.size()==retained.capacity();
    const auto capacity=grow?std::min(std::size_t(256),retained.capacity()*2):retained.capacity();
    const auto charge=sizeof(LayerAnimationEdit::Data);
    const auto entry_bytes=animation_add(charge,animation_bytes(value));
    const auto previous_capacity=retained.capacity();
    auto peak=animation_add(metadata_bytes(),entry_bytes);
    if (grow) peak=animation_add(peak,capacity*sizeof(retained.front()));
    if (peak>data_->limits.max_metadata_bytes)
        throw std::length_error("animation candidate exceeds its peak metadata budget");
    std::vector<std::weak_ptr<const LayerAnimationValue>> expanded;
    if (grow) {
        expanded.reserve(capacity);
        if (expanded.capacity()>256
            ||animation_add(animation_add(metadata_bytes(),entry_bytes),
                expanded.capacity()*sizeof(retained.front()))>data_->limits.max_metadata_bytes)
            throw std::length_error("animation retained registry allocation exceeds its actual capacity budget");
        for (const auto& old:retained) expanded.push_back(old);
    }
    auto next=std::make_shared<LayerAnimationEdit::Data>();
    next->owner=data_; next->revision=data_->revision;
    next->value=std::make_shared<const LayerAnimationValue>(std::move(value));
    if (grow) { expanded.push_back(next->value); retained.swap(expanded); }
    else retained.push_back(next->value);
    data_->reserved=animation_add(data_->reserved,charge); next->charge=charge;
    // record after the no-throw publication of the prepared lease.
    // The temporary replacement vector's full capacity was charged above.
    const auto registry_growth=(retained.capacity()-previous_capacity)*sizeof(retained.front());
    record_animation_metadata_growth(entry_bytes+registry_growth);
    LayerAnimationEdit edit; edit.data_=std::move(next); return edit;
}
std::shared_ptr<LayerAnimationState> LayerAnimationState::clone() const {
    auto result=std::make_shared<LayerAnimationState>(data_->limits);
    auto edit=result->prepare(copy_value());
    if (!result->commit(std::move(edit))) throw std::logic_error("fresh animation copy was invalidated");
    return result;
}
LayerAnimationFramesView LayerAnimationState::ref_frames() { return LayerAnimationFramesView(shared_from_this()); }
LayerAnimationEdit LayerAnimationState::prepare_init(std::shared_ptr<const AnimeFrame> frame) {
    if (!frame) throw std::invalid_argument("animation Init requires an actual nonnull frame");
    LayerAnimationValue value; value.frames.emplace(0,std::move(frame)); return prepare(std::move(value));
}
LayerAnimationEdit LayerAnimationState::prepare_add(std::uint32_t key,std::shared_ptr<const AnimeFrame> frame) {
    auto value=copy_value(); if (key) value.frames.insert_or_assign(key,std::move(frame)); return prepare(std::move(value));
}
LayerAnimationEdit LayerAnimationState::prepare_repeat(std::int32_t repeat) {
    auto value=copy_value(); value.remaining_repeat=repeat; return prepare(std::move(value));
}
LayerAnimationEdit LayerAnimationState::prepare_phase(std::uint32_t now,LayerAnimationPhase phase) {
    auto value=copy_value();
    switch (phase) {
    case LayerAnimationPhase::execute: case LayerAnimationPhase::display: calculate_frame(value,now); break;
    case LayerAnimationPhase::update_query: if (!(value.dirty&4)) calculate_frame(value,now); break;
    default: throw std::invalid_argument("unknown animation phase");
    }
    return prepare(std::move(value));
}
LayerAnimationEdit LayerAnimationState::prepare_consumed(std::uint32_t bits) {
    auto value=copy_value(); value.dirty&=~bits; return prepare(std::move(value));
}
LayerAnimationEdit LayerAnimationState::prepare_restore(LayerAnimationValue value) {
    return prepare(std::move(value));
}
bool LayerAnimationState::can_commit(const LayerAnimationEdit& edit) const noexcept {
    return edit.data_&&edit.data_->owner==data_&&!edit.data_->committed&&edit.data_->value
        &&edit.data_->revision==data_->revision&&data_->revision!=std::numeric_limits<std::uint64_t>::max();
}
bool LayerAnimationState::commit(LayerAnimationEdit&& edit) noexcept {
    if (!can_commit(edit)) return false;
    data_->value.swap(edit.data_->value); ++data_->revision;
    edit.data_->committed=true; return true;
}
LayerAnimationEdit LayerAnimationState::stage_rollback() const {
    LayerAnimationEdit state;
    state.data_ = std::make_unique<LayerAnimationEdit::Data>();
    state.data_->owner = data_;
    state.data_->value = data_->value;
    state.data_->revision = data_->revision;
    return state;
}
void LayerAnimationState::rollback(LayerAnimationEdit&& state) noexcept {
    if (!state.data_ || state.data_->owner != data_ || state.data_->committed) std::terminate();
    data_->value.swap(state.data_->value);
    data_->revision = state.data_->revision;
    state.data_->committed = true;
}
std::shared_ptr<const AnimeFrame> LayerAnimationState::selected_frame() const {
    const auto found=data_->value->frames.find(data_->value->frame_time_ms);
    if (found==data_->value->frames.end()||!found->second) return {};
    return found->second;
}
bool LayerAnimationState::playing() const noexcept {
    const auto frame=data_->value->frames.find(data_->value->frame_time_ms);
    return frame!=data_->value->frames.end()&&std::next(frame)!=data_->value->frames.end()&&bool(std::next(frame)->second);
}
LayerAnimationFramesView::LayerAnimationFramesView(std::shared_ptr<LayerAnimationState> owner):owner_(std::move(owner)) {}
std::shared_ptr<const LayerAnimationValue> LayerAnimationFramesView::read() const noexcept { return owner_->read(); }
LayerAnimationEdit LayerAnimationFramesView::prepare_set(std::uint32_t key,std::shared_ptr<const AnimeFrame> frame) const {
    auto value=owner_->copy_value(); value.frames.insert_or_assign(key,std::move(frame)); return owner_->prepare(std::move(value));
}
LayerAnimationEdit LayerAnimationFramesView::prepare_erase(std::uint32_t key) const {
    auto value=owner_->copy_value(); value.frames.erase(key); return owner_->prepare(std::move(value));
}
bool LayerAnimationFramesView::can_commit(const LayerAnimationEdit& edit) const noexcept { return owner_->can_commit(edit); }
bool LayerAnimationFramesView::commit(LayerAnimationEdit&& edit) const noexcept { return owner_->commit(std::move(edit)); }
LayerAnimationOwner::LayerAnimationOwner(std::shared_ptr<LayerPropertyOwners> properties):properties_(std::move(properties)) {
    if (!properties_) throw std::invalid_argument("Animation owner requires the actual property authority");
    LayerPropertyValue value;
    value.surface.availability=LayerSurfaceAvailability::absent;
    value.cache.availability=LayerSurfaceAvailability::absent;
    value.animation_state=std::make_shared<LayerAnimationState>();
    property_=properties_->create(std::move(value));
}
std::shared_ptr<LayerAnimationOwner> LayerAnimationOwner::create(std::shared_ptr<LayerPropertyOwners> properties) {
    return std::shared_ptr<LayerAnimationOwner>(new LayerAnimationOwner(std::move(properties)));
}
const void* LayerAnimationOwner::identity() const noexcept { return this; }
std::shared_ptr<LayerOwnedChild> LayerAnimationOwner::clone_owner(bool copy_state) const {
    auto result=create(properties_);
    if (copy_state) result->property_=properties_->copy_property(property_);
    return result;
}
LayerPropertyView LayerAnimationOwner::property(bool) const { return property_; }
void LayerAnimationOwner::project(Scene& destination,SceneNodeId parent,SceneNodeId& next_id,bool pending) const {
    const auto value=property_.snapshot();
    project_layer_animation(value,*value.animation_state->read(),destination,parent,next_id,pending);
}
void execute_layer_animation_frame(const LayerAnimationValue& selection,
    const LayerChildExecutionContext& context) {
    const auto found = selection.frames.find(selection.frame_time_ms);
    if (found == selection.frames.end() || !found->second || !found->second->owner)
        throw std::logic_error("Animation Execute requires the actual selected frame owner");
    const auto selected = found->second;
    selected->owner->execute(context);
}
SceneAttachment layer_animation_frame_attachment(const LayerAnimationValue& selection,
    SceneLimits limits, bool pending) {
    const auto found=selection.frames.find(selection.frame_time_ms);
    if (found==selection.frames.end() || !found->second || !found->second->owner)
        throw std::logic_error("Animation attachment requires its actual retained selected frame");
    auto scene=std::make_shared<Scene>(limits);
    SceneNodeId next_id=1;
    found->second->owner->project(*scene,scene_root,next_id,pending);
    SceneAttachment result;
    result.scene=std::move(scene);
    return result;
}
void project_layer_animation(const LayerPropertyValue& value,const LayerAnimationValue& selection,
    Scene& destination,SceneNodeId parent,SceneNodeId& next_id,bool pending) {
    if (!next_id||next_id==std::numeric_limits<SceneNodeId>::max()) throw std::length_error("Animation projection identity exhausted");
    if (value.node.kind!=SceneNodeKind::group) throw std::logic_error("Animation outer layer projection requires its logical group property");
    const auto found=selection.frames.find(selection.frame_time_ms);
    if (found==selection.frames.end()||!found->second)
        throw std::logic_error("Animation selected null/missing frame is outside supported rendering");
    const auto& selected=found->second;
    if (!selected->owner) throw std::logic_error("Animation Scene projection needs its actual frame object producer");
    // The bounded consumer rejects an unusable selection before publishing its
    // outer node. A false clone still owns an empty table, not an invented frame.
    const auto id=next_id++;
    destination.create(id,value.node,parent);
    selected->owner->project(destination,id,next_id,pending);
}
} // namespace selenis
