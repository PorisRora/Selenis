// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include "key_config.hpp"
#include "render_types.hpp"
#include "variables.hpp"
#include <optional>

namespace selenis {
// Requested Windows Rev3139 renderer identity. Bridge uses its own decoder and
// renderer; these values do not assert a VMR/EVR backend implementation.
enum class VideoBackendMode { vmr7 = 0, vmr9 = 1, enhanced = 2, vmr7_deferred = 3 };
enum class VideoAspectPolicy { stretch, preserve_picture };
enum class VideoSkipPolicy { none = 0, advance_or_active_skip = 1, cancel_decide = 2 };
// Final fields only. Layer identity and stream ownership belong to Runtime.
struct VideoCommandRequest {
    std::string file;
    std::optional<std::string> layer;
    bool loop = false;
    VideoBackendMode requested_backend = VideoBackendMode::vmr7;
    VideoSkipPolicy skip_policy = VideoSkipPolicy::advance_or_active_skip;
    VideoAspectPolicy aspect_policy = VideoAspectPolicy::preserve_picture;
};
// Bounded int32 C-prefix parsing; fullscreen modes 0..3 and skip values 0..2.
// Layer loop follows the pinned Windows literal-zero selector.
VideoCommandRequest prepare_video_command(const ScriptTag& tag);
VideoAspectPolicy video_aspect_policy(VideoBackendMode requested_backend);
// Positive int32 dimensions. Preserve-picture uses float ratio arithmetic,
// truncates the fitted extent, and centers the integer rectangle. A fitted
// extent may be zero; renderers then leave the clear background visible.
PixelRect fullscreen_video_bounds(VideoAspectPolicy aspect_policy,
    unsigned media_width, unsigned media_height, unsigned viewport_width, unsigned viewport_height);
struct VideoViewport {
    unsigned width = 0, height = 0;
};
// Pinned Windows3139 mode3 uses the default VMR7 branch but skips its initial
// SetVideoPosition. Preserve that empty destination until an explicit resize
// or a real viewport change. Observing the first DrawList alone is not resize.
class FullscreenVideoPresentation {
public:
    FullscreenVideoPresentation(VideoBackendMode backend, unsigned media_width,
        unsigned media_height, std::optional<VideoViewport> initial_viewport = {});
    PixelRect observe_viewport(unsigned width, unsigned height);
    void resize(unsigned width, unsigned height);
    PixelRect bounds() const noexcept { return bounds_; }
    VideoBackendMode requested_backend() const noexcept { return backend_; }
private:
    VideoBackendMode backend_;
    unsigned media_width_, media_height_;
    std::optional<VideoViewport> viewport_;
    PixelRect bounds_{};
};
// Actual configured role0/1 Decide, including the fixed Windows Alt+Enter
// exclusion. active_skip must come from a verified existing producer; false
// explicitly leaves that native branch unconnected. This does not tick input,
// set key flags, stop playback, or restore the caller's caret.
bool video_skip_requested(VideoSkipPolicy skip_policy, const KeyConfiguration& configuration,
    const ConfiguredRawKeyQuery& live_query, bool active_skip = false);
// Read the existing top-local/main s.videovol once, without creating a missing
// value. Int32 is direct; strings use the observed decimal/initial-0x C-prefix
// conversion in a bounded uint32 domain. Returns raw gain; the playback owner
// passes this snapshot to its real PCM consumer. Missing value gives zero.
std::int32_t fullscreen_video_gain(const VariableStore& variables);
}
