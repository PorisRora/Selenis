// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/command_policy.hpp"
#include "selenis/video_commands.hpp"
#include "selenis/layer_tree.hpp"
#include "selenis/lifecycle_commands.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace selenis {
namespace {
bool ascii_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}
std::int32_t variable_integer_prefix(std::string_view text) {
    if (text.size() > 16*1024)
        throw std::length_error("video volume string exceeds project 16-KiB bound");
    text = text.substr(0, text.find('\0'));
    const unsigned base = text.size() >= 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X') ? 16 : 10;
    std::size_t index = 0;
    while (index < text.size() && ascii_space(text[index])) ++index;
    bool negative = false;
    if (index < text.size() && (text[index] == '-' || text[index] == '+'))
        negative = text[index++] == '-';
    if (base == 16) index += 2;
    std::uint32_t magnitude = 0;
    const auto maximum = std::numeric_limits<std::uint32_t>::max();
    while (index < text.size()) {
        const unsigned char byte = static_cast<unsigned char>(text[index++]);
        const unsigned digit = byte >= '0' && byte <= '9' ? byte-'0'
            : byte >= 'a' && byte <= 'f' ? byte-'a'+10 : byte >= 'A' && byte <= 'F' ? byte-'A'+10 : 16;
        if (digit >= base) break;
        if (magnitude > (maximum-digit)/base)
            throw std::out_of_range("video volume numeric prefix exceeds uint32");
        magnitude = magnitude*base+digit;
    }
    const std::uint32_t bits = negative ? std::uint32_t{0}-magnitude : magnitude;
    if (bits <= static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()))
        return static_cast<std::int32_t>(bits);
    return static_cast<std::int32_t>(static_cast<std::int64_t>(bits)-(std::int64_t{1}<<32));
}
int positive_dimension(unsigned value) {
    if (!value || value > static_cast<unsigned>(std::numeric_limits<int>::max()))
        throw std::invalid_argument("fullscreen video dimensions require positive int32 values");
    return static_cast<int>(value);
}
int fitted_extent(float value, int viewport_extent) {
    const double truncated = std::trunc(static_cast<double>(value));
    if (!std::isfinite(truncated) || truncated < 0
        || truncated > std::numeric_limits<int>::max())
        throw std::out_of_range("fullscreen video fitted extent exceeds int32");
    // Guard float rounding at large dimension boundaries; the destination
    // rectangle must remain inside the supplied viewport.
    return std::min(static_cast<int>(truncated), viewport_extent);
}
bool configured_video_decide(std::int32_t role, const KeyConfiguration& configuration,
                             const ConfiguredRawKeyQuery& live_query) {
    if (!configuration.is_decide(role, live_query)) return false;
    const auto bindings = configuration.bindings(role);
    if (!bindings.count(13)) return true;
    return !(live_query(18, KeyQuery::down) && live_query(13, KeyQuery::decide));
}
}
VideoCommandRequest prepare_video_command(const ScriptTag& tag) {
    (void)validate_tag(tag);
    if (tag.name != "video") throw std::invalid_argument("expected video command");
    VideoCommandRequest request;
    const auto id = tag.parameters.find("id"), file = tag.parameters.find("file");
    if (file == tag.parameters.end() || file->second.empty() || file->second.size() > 1024)
        throw std::invalid_argument("video requires a resource path of 1..1024 bytes");
    request.file = file->second;
    if (id != tag.parameters.end() && (!command_log_and_return || !id->second.empty())) {
        if (id->second.empty()) throw std::invalid_argument("video layer ID cannot be empty");
        (void)LayerPath::parse(id->second);
        request.layer = id->second;
    }
    for (const auto& field : tag.parameters) {
        if (field.first == "file" || field.first == "id" || event_routing_field(tag, field.first)) continue;
        if (request.layer && field.first == "loop") {
            request.loop = field.second != "0";
        } else if (!request.layer && field.first == "skip") {
            const auto value = lifecycle_int32_prefix(field.second);
            if (value < 0 || value > 2)
                throw std::invalid_argument("fullscreen video skip supports values 0..2 only");
            request.skip_policy = static_cast<VideoSkipPolicy>(value);
        } else if (!request.layer && field.first == "mode") {
            const auto value = lifecycle_int32_prefix(field.second);
            if (value < 0 || value > 3)
                throw std::invalid_argument("fullscreen video mode supports values 0..3 only");
            request.requested_backend = static_cast<VideoBackendMode>(value);
            request.aspect_policy = video_aspect_policy(request.requested_backend);
        } else { if (!command_log_and_return) throw std::invalid_argument("unsupported video field: " + field.first); }
    }
    return request;
}
VideoAspectPolicy video_aspect_policy(VideoBackendMode requested_backend) {
    switch (requested_backend) {
    case VideoBackendMode::vmr7:
    case VideoBackendMode::vmr9:
    case VideoBackendMode::enhanced:
    case VideoBackendMode::vmr7_deferred: return VideoAspectPolicy::preserve_picture;
    }
    throw std::invalid_argument("unknown fullscreen video backend mode");
}
PixelRect fullscreen_video_bounds(VideoAspectPolicy aspect_policy,
    unsigned media_width, unsigned media_height, unsigned viewport_width, unsigned viewport_height) {
    const int mw = positive_dimension(media_width), mh = positive_dimension(media_height);
    const int vw = positive_dimension(viewport_width), vh = positive_dimension(viewport_height);
    switch (aspect_policy) {
    case VideoAspectPolicy::stretch: return {0, 0, vw, vh};
    case VideoAspectPolicy::preserve_picture: break;
    default: throw std::invalid_argument("unknown fullscreen video aspect policy");
    }
    const float ratio = static_cast<float>(mw) / static_cast<float>(mh);
    const float viewport_ratio = static_cast<float>(vw) / static_cast<float>(vh);
    if (ratio >= viewport_ratio) {
        const int height = fitted_extent(static_cast<float>(vw) / ratio, vh);
        return {0, (vh-height)/2, vw, height};
    }
    const int width = fitted_extent(static_cast<float>(vh) * ratio, vw);
    return {(vw-width)/2, 0, width, vh};
}
FullscreenVideoPresentation::FullscreenVideoPresentation(VideoBackendMode backend,
    unsigned media_width, unsigned media_height, std::optional<VideoViewport> initial_viewport)
    : backend_(backend), media_width_(media_width), media_height_(media_height) {
    (void)video_aspect_policy(backend);
    (void)positive_dimension(media_width);
    (void)positive_dimension(media_height);
    if (initial_viewport) {
        (void)positive_dimension(initial_viewport->width);
        (void)positive_dimension(initial_viewport->height);
        if (backend != VideoBackendMode::vmr7_deferred)
            resize(initial_viewport->width, initial_viewport->height);
        else viewport_ = initial_viewport;
    }
}
PixelRect FullscreenVideoPresentation::observe_viewport(unsigned width, unsigned height) {
    (void)positive_dimension(width);
    (void)positive_dimension(height);
    if (!viewport_) {
        if (backend_ == VideoBackendMode::vmr7_deferred) viewport_ = VideoViewport{width, height};
        else resize(width, height);
    } else if (viewport_->width != width || viewport_->height != height) resize(width, height);
    return bounds_;
}
void FullscreenVideoPresentation::resize(unsigned width, unsigned height) {
    // Compute before publication: a failed resize keeps the old viewport and
    // destination. Mode3 shares VMR7's resize calculation, not EVR's startup.
    const auto candidate = fullscreen_video_bounds(video_aspect_policy(backend_),
        media_width_, media_height_, width, height);
    viewport_ = VideoViewport{width, height};
    bounds_ = candidate;
}
bool video_skip_requested(VideoSkipPolicy skip_policy, const KeyConfiguration& configuration,
    const ConfiguredRawKeyQuery& live_query, bool active_skip) {
    switch (skip_policy) {
    case VideoSkipPolicy::none: return false;
    case VideoSkipPolicy::advance_or_active_skip:
        return configured_video_decide(0, configuration, live_query) || active_skip;
    case VideoSkipPolicy::cancel_decide:
        return configured_video_decide(1, configuration, live_query);
    }
    throw std::invalid_argument("unknown fullscreen video skip policy");
}
std::int32_t fullscreen_video_gain(const VariableStore& variables) {
    const auto value = variables.peek("s.videovol");
    if (!value) return 0;
    if (const auto* number = std::get_if<std::int32_t>(&*value)) return *number;
    return variable_integer_prefix(std::get<std::string>(*value));
}
}
