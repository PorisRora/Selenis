// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/video_service.hpp"
#include <utility>
namespace selenis {
// Exclusive media consumer. Optional video decode uses only its owned decoder
// and ResourceStream; no Runtime, provider lookup, Scene or Lua callbacks.
class MediaAudioOutput {
public:
    MediaAudioOutput(AudioOutput audio, VideoAudioOutput video = {}, bool has_video = false)
        : audio_(std::move(audio)), video_(std::move(video)), has_video_(has_video) {}
    MediaAudioOutput(MediaAudioOutput&&) noexcept = default;
    MediaAudioOutput& operator=(MediaAudioOutput&&) noexcept = default;
    bool active() const { return audio_.active() && (!has_video_ || video_.active()); }
    AudioMixResult mix(std::size_t frames) {
        return has_video_ ? video_.combine(audio_, frames) : audio_.mix(frames);
    }
    void close() { video_.close(); audio_.close(); }
    std::uint64_t video_missing_frames() const { return video_.missing_frames(); }
private:
    AudioOutput audio_;
    VideoAudioOutput video_;
    bool has_video_;
};
}
